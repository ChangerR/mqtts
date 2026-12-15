#include "mqtt_define.h"
#include "mqtt_event_notifier.h"
#include "mqtt_runtime.h"

#include <errno.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <thread>

#include <gtest/gtest.h>

namespace {

const int kCycleItems = 100000;

struct NotifyFirstContext
{
  mqtt::runtime::EventNotifier* notifier;
  int result;
  int64_t elapsed_ms;
  bool done;
};

struct CrossWakeContext
{
  mqtt::runtime::EventNotifier* notifier;
  std::atomic<int64_t> notify_ns;
  int result;
  int64_t delay_us;
  bool done;

  CrossWakeContext() : notifier(nullptr), notify_ns(0), result(0), delay_us(-1), done(false) {}
};

struct IdleContext
{
  mqtt::runtime::EventNotifier* notifier;
  int loops;
  bool done;
};

struct CycleContext
{
  mqtt::runtime::EventNotifier* notifier;
  std::mutex mutex;
  int pending;
  int consumed;
  int timeouts;
  int64_t max_wait_ms;
  bool done;

  CycleContext()
      : notifier(nullptr), pending(0), consumed(0), timeouts(0), max_wait_ms(0), done(false)
  {
  }
};

int64_t steady_ns()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void* notify_first_task(void* arg)
{
  NotifyFirstContext* ctx = static_cast<NotifyFirstContext*>(arg);
  const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  ctx->result = ctx->notifier->wait(1000);
  ctx->elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
  ctx->done = true;
  return nullptr;
}

int stop_when_notify_first_done(void* arg)
{
  NotifyFirstContext* ctx = static_cast<NotifyFirstContext*>(arg);
  return ctx->done ? -1 : 0;
}

void* cross_wake_task(void* arg)
{
  CrossWakeContext* ctx = static_cast<CrossWakeContext*>(arg);
  ctx->result = ctx->notifier->wait(2000);
  const int64_t now_ns = steady_ns();
  const int64_t notify_ns = ctx->notify_ns.load(std::memory_order_seq_cst);
  ctx->delay_us = (now_ns - notify_ns) / 1000;
  ctx->done = true;
  return nullptr;
}

int stop_when_cross_wake_done(void* arg)
{
  CrossWakeContext* ctx = static_cast<CrossWakeContext*>(arg);
  return ctx->done ? -1 : 0;
}

void* idle_wait_task(void* arg)
{
  IdleContext* ctx = static_cast<IdleContext*>(arg);
  const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  int loops = 0;
  while (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                               start)
             .count() < 500) {
    ctx->notifier->wait(100);
    ++loops;
  }
  ctx->loops = loops;
  ctx->done = true;
  return nullptr;
}

int stop_when_idle_done(void* arg)
{
  IdleContext* ctx = static_cast<IdleContext*>(arg);
  return ctx->done ? -1 : 0;
}

void* cycle_consumer_task(void* arg)
{
  CycleContext* ctx = static_cast<CycleContext*>(arg);
  const std::chrono::steady_clock::time_point deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (ctx->consumed < kCycleItems && std::chrono::steady_clock::now() < deadline) {
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    const int wait_ret = ctx->notifier->wait(100);
    const int64_t elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - start)
                                   .count();
    if (elapsed_ms > ctx->max_wait_ms) {
      ctx->max_wait_ms = elapsed_ms;
    }
    if (MQ_ERR_TIMEOUT == wait_ret) {
      ++ctx->timeouts;
    }
    std::lock_guard<std::mutex> guard(ctx->mutex);
    ctx->consumed += ctx->pending;
    ctx->pending = 0;
  }
  ctx->done = true;
  return nullptr;
}

int stop_when_cycle_done(void* arg)
{
  CycleContext* ctx = static_cast<CycleContext*>(arg);
  return ctx->done ? -1 : 0;
}

void cycle_producer(CycleContext* ctx)
{
  for (int i = 0; i < kCycleItems; ++i) {
    {
      std::lock_guard<std::mutex> guard(ctx->mutex);
      ++ctx->pending;
    }
    ctx->notifier->notify();
  }
}

class EventNotifierTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    mqtt::runtime::current_runtime().enable_async_syscalls();
    ASSERT_EQ(MQ_SUCCESS, notifier_.init());
  }

  void TearDown() override { notifier_.destroy(); }

  mqtt::runtime::EventNotifier notifier_;
};

TEST_F(EventNotifierTest, NotifyBeforeWaitIsNotLost)
{
  ASSERT_EQ(MQ_SUCCESS, notifier_.notify());

  NotifyFirstContext ctx;
  ctx.notifier = &notifier_;
  ctx.result = MQ_ERR_INTERNAL;
  ctx.elapsed_ms = -1;
  ctx.done = false;

  mqtt::runtime::TaskHandle task =
      mqtt::runtime::current_runtime().spawn(notify_first_task, &ctx, 64 * 1024);
  ASSERT_TRUE(task.is_valid());
  mqtt::runtime::current_runtime().run_event_loop(stop_when_notify_first_done, &ctx);

  std::cout << "NotifyBeforeWaitIsNotLost elapsed_ms=" << ctx.elapsed_ms << std::endl;
  EXPECT_TRUE(ctx.done);
  EXPECT_EQ(MQ_SUCCESS, ctx.result);
  EXPECT_LT(ctx.elapsed_ms, 50);
}

TEST_F(EventNotifierTest, CrossThreadNotifyWakesWaiter)
{
  CrossWakeContext ctx;
  ctx.notifier = &notifier_;
  ctx.result = MQ_ERR_INTERNAL;

  mqtt::runtime::TaskHandle task =
      mqtt::runtime::current_runtime().spawn(cross_wake_task, &ctx, 64 * 1024);
  ASSERT_TRUE(task.is_valid());

  std::thread producer([&ctx]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    ctx.notify_ns.store(steady_ns(), std::memory_order_seq_cst);
    ctx.notifier->notify();
  });
  mqtt::runtime::current_runtime().run_event_loop(stop_when_cross_wake_done, &ctx);
  producer.join();

  std::cout << "CrossThreadNotifyWakesWaiter delay_us=" << ctx.delay_us << std::endl;
  EXPECT_TRUE(ctx.done);
  EXPECT_EQ(MQ_SUCCESS, ctx.result);
  EXPECT_LT(ctx.delay_us, 20 * 1000);
}

TEST_F(EventNotifierTest, CoalescesWritesUntilConsumed)
{
  for (int i = 0; i < 10000; ++i) {
    ASSERT_EQ(MQ_SUCCESS, notifier_.notify());
  }

  uint64_t value = 0;
  const long nread = ::syscall(SYS_read, notifier_.get_fd(), &value, sizeof(value));
  ASSERT_EQ(static_cast<long>(sizeof(value)), nread);
  EXPECT_EQ(1u, value);
}

TEST_F(EventNotifierTest, WaitTimesOutWithoutNotify)
{
  const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  const int wait_ret = notifier_.wait(30);
  const int64_t elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - start)
                                 .count();

  std::cout << "WaitTimesOutWithoutNotify elapsed_ms=" << elapsed_ms << std::endl;
  EXPECT_EQ(MQ_ERR_TIMEOUT, wait_ret);
  EXPECT_GE(elapsed_ms, 25);
  EXPECT_LE(elapsed_ms, 300);
}

TEST_F(EventNotifierTest, IdleWaitDoesNotSpin)
{
  IdleContext ctx;
  ctx.notifier = &notifier_;
  ctx.loops = 0;
  ctx.done = false;

  mqtt::runtime::TaskHandle task =
      mqtt::runtime::current_runtime().spawn(idle_wait_task, &ctx, 64 * 1024);
  ASSERT_TRUE(task.is_valid());
  mqtt::runtime::current_runtime().run_event_loop(stop_when_idle_done, &ctx);

  std::cout << "IdleWaitDoesNotSpin loops=" << ctx.loops << std::endl;
  EXPECT_TRUE(ctx.done);
  EXPECT_LE(ctx.loops, 7);
  EXPECT_GE(ctx.loops, 1);
}

TEST_F(EventNotifierTest, RepeatedCycleNoLostWakeup)
{
  CycleContext ctx;
  ctx.notifier = &notifier_;

  mqtt::runtime::TaskHandle task =
      mqtt::runtime::current_runtime().spawn(cycle_consumer_task, &ctx, 64 * 1024);
  ASSERT_TRUE(task.is_valid());

  std::thread producer(cycle_producer, &ctx);
  mqtt::runtime::current_runtime().run_event_loop(stop_when_cycle_done, &ctx);
  producer.join();

  std::cout << "RepeatedCycleNoLostWakeup consumed=" << ctx.consumed << " timeouts=" << ctx.timeouts
            << " max_wait_ms=" << ctx.max_wait_ms << std::endl;
  EXPECT_TRUE(ctx.done);
  EXPECT_EQ(kCycleItems, ctx.consumed);
  EXPECT_EQ(0, ctx.timeouts);
}

}  // namespace
