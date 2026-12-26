#include "mqtt_session_manager_v2.h"
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <memory>
#include <sstream>
#include <unordered_map>
#include <utility>
#include "logger.h"
#include "mqtt_define.h"
#include "mqtt_protocol_handler.h"
#include "mqtt_retain_store.h"
#include "mqtt_runtime.h"

// 错误代码已在mqtt_define.h中统一定义

namespace mqtt {
namespace {

thread_local uint64_t queue_full_dropped = 0;
thread_local const char* queue_full_detail = "";
thread_local std::chrono::steady_clock::time_point queue_full_last_report{};
thread_local std::chrono::steady_clock::time_point queue_full_last_drop{};

// 本线程自己的 eventfd。线程退出时关掉，不占用跨线程唤醒那只 armed_ 计数。
class ThreadEventFd
{
 public:
  ThreadEventFd() : fd_(-1) {}
  ~ThreadEventFd()
  {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }
  int get()
  {
    if (fd_ < 0) {
      fd_ = static_cast<int>(::syscall(SYS_eventfd2, 0, EFD_NONBLOCK | EFD_CLOEXEC));
    }
    return fd_;
  }

  ThreadEventFd(const ThreadEventFd&) = delete;
  ThreadEventFd& operator=(const ThreadEventFd&) = delete;

 private:
  int fd_;
};

// 连续派发时让出一次。写完再等本线程 eventfd，下一轮 epoll 马上返回，不是 1ms 硬睡。
void yield_to_event_loop(int timeout_ms)
{
  static thread_local ThreadEventFd event_fd;
  const int fd = event_fd.get();
  if (fd >= 0) {
    const uint64_t one = 1;
    (void)::syscall(SYS_write, fd, &one, sizeof(one));
    (void)runtime::current_runtime().wait_readable(fd, timeout_ms);
    uint64_t value = 0;
    (void)::syscall(SYS_read, fd, &value, sizeof(value));
  }
}

void emit_queue_full_log()
{
  LOG_ERROR("Message queue is full, {} ({} drops since last report)", queue_full_detail,
            queue_full_dropped);
  queue_full_dropped = 0;
  queue_full_last_report = std::chrono::steady_clock::now();
}

void log_queue_full(const char* detail, size_t n = 1)
{
  // One ERROR line per dropped message fills a 10 MiB log in a few seconds and
  // contends the shared sink mutex on every publisher coroutine.
  if (!(n == 0)) {
    const auto now = std::chrono::steady_clock::now();
    queue_full_dropped += n;
    queue_full_detail = detail;
    queue_full_last_drop = now;
    if (!(queue_full_last_report.time_since_epoch().count() != 0 &&
          now - queue_full_last_report < std::chrono::seconds(1))) {
      emit_queue_full_log();
    }
  }
}

void flush_queue_full_log()
{
  // Report the last incomplete 1s window after drops have stopped.
  if (!(queue_full_dropped == 0)) {
    const auto now = std::chrono::steady_clock::now();
    if (!(now - queue_full_last_drop < std::chrono::seconds(1))) {
      emit_queue_full_log();
    }
  }
}

// Rate-limit "Failed to dispatch" the same way as log_queue_full. Counters are
// thread_local and flushed from eventloop_callback on the calling thread.
//
// Live MQTT publish, SUBSCRIBE retain replay, and will delivery all run on
// libco event-thread coroutines (handle_publish; eventloop_callback ->
// process_due_wills / deliver_retained). A publisher may enqueue onto another
// event thread's pending_messages_ (see the header note that other threads
// write this queue); the increment still lives on the publisher's event
// thread, which also runs flush_queue_full_reports.
// Cluster MQTTForwardingService may enqueue from its own worker thread /
// runtime, which does not call flush_queue_full_reports. Drops there are
// still reported on the first event and every 1s while dropping, but a
// leftover <1s window may be missed when drops stop on that thread.
thread_local uint64_t dispatch_fail_count = 0;
thread_local MQTTString dispatch_fail_client;
thread_local std::chrono::steady_clock::time_point dispatch_fail_last_report{};
thread_local std::chrono::steady_clock::time_point dispatch_fail_last{};

void emit_dispatch_fail_log()
{
  LOG_WARN("Failed to dispatch message to worker pool ({} since last report, last client: {})",
           dispatch_fail_count, from_mqtt_string(dispatch_fail_client));
  dispatch_fail_count = 0;
  dispatch_fail_last_report = std::chrono::steady_clock::now();
}

void log_dispatch_fail(const MQTTString& client_id)
{
  const auto now = std::chrono::steady_clock::now();
  ++dispatch_fail_count;
  dispatch_fail_client = client_id;
  dispatch_fail_last = now;
  if (!(dispatch_fail_last_report.time_since_epoch().count() != 0 &&
        now - dispatch_fail_last_report < std::chrono::seconds(1))) {
    emit_dispatch_fail_log();
  }
}

void flush_dispatch_fail_log()
{
  if (!(dispatch_fail_count == 0)) {
    const auto now = std::chrono::steady_clock::now();
    if (!(now - dispatch_fail_last < std::chrono::seconds(1))) {
      emit_dispatch_fail_log();
    }
  }
}

// Temporary postpone: destination worker is full, message stays in pending.
thread_local uint64_t dispatch_defer_count = 0;
thread_local MQTTString dispatch_defer_client;
thread_local std::chrono::steady_clock::time_point dispatch_defer_last_report{};
thread_local std::chrono::steady_clock::time_point dispatch_defer_last{};

void emit_dispatch_defer_log()
{
  LOG_WARN("deferred: worker full ({} since last report, last client: {})", dispatch_defer_count,
           from_mqtt_string(dispatch_defer_client));
  dispatch_defer_count = 0;
  dispatch_defer_last_report = std::chrono::steady_clock::now();
}

void log_dispatch_deferred(const MQTTString& client_id)
{
  const auto now = std::chrono::steady_clock::now();
  ++dispatch_defer_count;
  dispatch_defer_client = client_id;
  dispatch_defer_last = now;
  if (!(dispatch_defer_last_report.time_since_epoch().count() != 0 &&
        now - dispatch_defer_last_report < std::chrono::seconds(1))) {
    emit_dispatch_defer_log();
  }
}

void flush_dispatch_defer_log()
{
  if (!(dispatch_defer_count == 0)) {
    const auto now = std::chrono::steady_clock::now();
    if (!(now - dispatch_defer_last < std::chrono::seconds(1))) {
      emit_dispatch_defer_log();
    }
  }
}

// "handler not found" after clients disconnect while pending/worker queues
// still hold messages. Both call sites run on the owner libco event thread
// (SendWorkerPool workers are coroutines on that thread;
// internal_process_messages is the event-thread fallback). Flushed from
// eventloop_callback via flush_queue_full_reports.
thread_local uint64_t handler_nf_count = 0;
thread_local MQTTString handler_nf_client;
thread_local int handler_nf_worker = -1;
thread_local std::chrono::steady_clock::time_point handler_nf_last_report{};
thread_local std::chrono::steady_clock::time_point handler_nf_last{};

void emit_handler_not_found_log()
{
  if (handler_nf_worker >= 0) {
    LOG_WARN("Worker {}: handler not found for client: {} ({} since last report)",
             handler_nf_worker, from_mqtt_string(handler_nf_client), handler_nf_count);
  } else {
    LOG_WARN("Handler not found or invalid for client: {} ({} since last report)",
             from_mqtt_string(handler_nf_client), handler_nf_count);
  }
  handler_nf_count = 0;
  handler_nf_last_report = std::chrono::steady_clock::now();
}

void log_handler_not_found(const MQTTString& client_id, int worker_id)
{
  const auto now = std::chrono::steady_clock::now();
  ++handler_nf_count;
  handler_nf_client = client_id;
  handler_nf_worker = worker_id;
  handler_nf_last = now;
  if (!(handler_nf_last_report.time_since_epoch().count() != 0 &&
        now - handler_nf_last_report < std::chrono::seconds(1))) {
    emit_handler_not_found_log();
  }
}

void flush_handler_not_found_log()
{
  if (!(handler_nf_count == 0)) {
    const auto now = std::chrono::steady_clock::now();
    if (!(now - handler_nf_last < std::chrono::seconds(1))) {
      emit_handler_not_found_log();
    }
  }
}

bool mqtt_string_equals(const MQTTString& left, const std::string& right)
{
  bool same = false;
  if (left.size() == right.size()) {
    same = std::char_traits<char>::compare(left.data(), right.data(), left.size()) == 0;
  }
  return same;
}

// persisted_targets 为空时不要把 client id 转成 std::string。
bool persisted_target_contains(const std::vector<std::string>& persisted_targets,
                               const MQTTString& client_id)
{
  bool found = false;
  if (!persisted_targets.empty()) {
    const std::string target = from_mqtt_string(client_id);
    found = std::binary_search(persisted_targets.begin(), persisted_targets.end(), target);
  }
  return found;
}

const int kDispatcherIdleWaitMs = 100;
const int kDispatchBatch = 1024;
const int kDispatchYieldRounds = 4;
const int kStallWindowMs = 100;
const uint32_t kDispatchBurstPerClient = 32;
const uint32_t kMaxInWorkerPerClient = 256;
const int64_t kQos0FreshnessMs = 5000;

int64_t steady_ms_now()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

int64_t steady_ms_at(std::chrono::steady_clock::time_point when)
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(when.time_since_epoch()).count();
}

bool budget_is_stalled(const SessionQueueBudget& budget, int64_t now_ms, uint32_t)
{
  // 规划 14.4：慢消费者只看最近 100ms 内的写阻塞，外加这次 send 还没返回的等待。
  // 不能把「积压仍高于低水位」算进去。那样发布端不再等，队列降不到低水位，一次 EAGAIN
  // 就会把背压关掉。
  // 头几毫秒的 EAGAIN 仍按健康订阅者处理。调度抖动会让快订阅者短暂写不动，立刻关背压
  // 会把 2000 配额灌满并丢消息。真正的慢消费者会一直堵着，超过宽限期后不再反压发布者。
  bool stalled = false;
  if (budget.send_blocked.load(std::memory_order_acquire) != 0) {
    const int64_t started = budget.stall_started_ms.load(std::memory_order_acquire);
    stalled = started != 0 && (now_ms - started) >= kTransientStallGraceMs;
  } else {
    const int64_t last = budget.last_stall_ms.load(std::memory_order_acquire);
    stalled = last != 0 && (now_ms - last) < kStallWindowMs;
  }
  return stalled;
}

void release_pending_quota(PendingMessageInfo* message)
{
  if (message != NULL && message->quota_owner != NULL) {
    message->quota_owner->release_queued(message->budget);
  }
}

}  // namespace

//==============================================================================
// ThreadLocalSessionManager实现
//==============================================================================

ThreadLocalSessionManager::ThreadLocalSessionManager(std::thread::id thread_id,
                                                     MQTTAllocator* allocator)
    : thread_id_(thread_id),
      allocator_(allocator),
      initialized_(false),
      session_removal_timeout_ms_(3000),
      has_new_messages_(false),
      dispatcher_running_(false),
      dispatcher_stop_(false),
      inbox_count_(0),
      dispatch_blocked_(false),
      queued_total_(0),
      session_cap_(2000),
      thread_cap_(100000),
      backlog_messages_(0),
      handler_count_(0)
{
  // 构造函数只做简单的成员变量初始化
  // 复杂的初始化逻辑移到init()方法中
}

int ThreadLocalSessionManager::init()
{
  int ret = MQ_SUCCESS;
  if (initialized_) {
    ret = MQ_SUCCESS;
  } else if (!allocator_) {
    std::string child_name =
        "session_manager_" + std::to_string(std::hash<std::thread::id>{}(thread_id_));
    allocator_ = MQTTMemoryManager::get_instance().get_root_allocator()->create_child(
        child_name, MQTTMemoryTag::MEM_TAG_SESSION_MANAGER, 0);
    if (!allocator_) {
      LOG_ERROR("Failed to create allocator for ThreadLocalSessionManager");
      ret = MQ_ERR_SESSION_MANAGER_NOT_READY;
    }
  }

  if (MQ_SUCC(ret) && !initialized_) {
    LOG_INFO("ThreadLocalSessionManager initialized for thread: {} with allocator: {}",
             std::hash<std::thread::id>{}(thread_id_), allocator_->get_id());

    try {
      worker_pool_.reset(new SendWorkerPool(4, 1000));
      worker_pool_->set_session_manager(this);
      worker_pool_->start();
      LOG_DEBUG("SendWorkerPool initialized for thread: {}",
                std::hash<std::thread::id>{}(thread_id_));
    } catch (const std::exception& e) {
      LOG_ERROR("Failed to initialize SendWorkerPool: {}", e.what());
      ret = MQ_ERR_SESSION_MANAGER_NOT_READY;
    }
    if (MQ_SUCC(ret)) {
      start_dispatcher();
      initialized_ = true;
    }
  }
  return ret;
}

ThreadLocalSessionManager::~ThreadLocalSessionManager()
{
  stop_dispatcher();

  // 首先停止Worker池
  if (worker_pool_) {
    worker_pool_->stop();
    worker_pool_.reset();
  }

  CoroLockGuard sessions_lock(&sessions_mutex_);
  std::lock_guard<std::mutex> queue_lock(queue_mutex_);

  // 标记所有session为无效，等待引用计数归零
  for (const std::pair<const std::string, std::unique_ptr<SessionInfo>>& session : sessions_) {
    SessionInfo* info = session.second.get();
    info->is_valid.store(false);
    info->pending_removal.store(true);

    // 协程安全的等待所有引用释放
    if (!info->wait_for_zero_refs(5000)) {
      LOG_WARN("Timeout waiting for references to session: {}", session.first);
    }
  }

  sessions_.clear();
  handler_count_.store(0, std::memory_order_relaxed);

  // 清空待发送队列。消息析构时归还配额。
  const size_t pending_left = pending_messages_.size();
  release_messages(pending_messages_);
  note_inbox_removed(pending_left);
  for (std::unordered_map<std::string, ClientBacklog>::iterator it = backlogs_.begin();
       it != backlogs_.end(); ++it) {
    release_messages(it->second.messages);
  }
  backlogs_.clear();
  ready_clients_.clear();
  backlog_messages_ = 0;
  inbox_swap_.clear();

  // 通知所有等待的协程退出
  new_message_cond_.broadcast();

  LOG_INFO("ThreadLocalSessionManager destroyed for thread: {}",
           std::hash<std::thread::id>{}(thread_id_));
}

int ThreadLocalSessionManager::register_handler(const MQTTString& client_id,
                                                MQTTProtocolHandler* handler)
{
  if (!initialized_) {
    LOG_ERROR("ThreadLocalSessionManager not initialized");
    return MQ_ERR_SESSION_MANAGER_NOT_READY;
  }

  if (!handler) {
    LOG_ERROR("Cannot register handler: handler is null");
    return MQ_ERR_PARAM_V2;
  }

  CoroLockGuard lock(&sessions_mutex_);

  std::string client_id_str = from_mqtt_string(client_id);

  // 检查是否已存在相同的client_id
  std::unordered_map<std::string, std::unique_ptr<SessionInfo>>::iterator existing =
      sessions_.find(client_id_str);
  const bool replacing = existing != sessions_.end();
  if (replacing) {
    LOG_WARN("Client ID already exists in thread, replacing: {}", client_id_str);

    // 安全移除旧session：引用未归零时拒绝替换，避免 UAF
    SessionInfo* old_info = existing->second.get();
    old_info->is_valid.store(false);
    old_info->pending_removal.store(true);

    if (!old_info->wait_for_zero_refs(session_removal_timeout_ms_)) {
      LOG_WARN("Timeout waiting for old session references, keeping existing handler: {}",
               client_id_str);
      old_info->is_valid.store(true);
      old_info->pending_removal.store(false);
      return MQ_ERR_TIMEOUT_V2;
    }
  }

  // 创建新的SessionInfo
  sessions_[client_id_str] = std::unique_ptr<SessionInfo>(new SessionInfo(handler));
  if (!replacing) {
    handler_count_.fetch_add(1, std::memory_order_relaxed);
  }

  LOG_DEBUG("Handler registered in thread: {} (total sessions: {})", client_id_str,
            sessions_.size());

  return MQ_SUCCESS;
}

int ThreadLocalSessionManager::unregister_handler(const MQTTString& client_id)
{
  int ret = 0;
  std::string client_id_str = from_mqtt_string(client_id);
  CoroLockGuard lock(&sessions_mutex_);
  auto it = sessions_.find(client_id_str);
  if (it == sessions_.end()) {
    LOG_WARN("Attempt to unregister non-existent handler: {}", client_id_str);
    ret = MQ_ERR_NOT_FOUND_V2;
  } else {
    // 安全移除session：引用未归零时保留 SessionInfo，避免 UAF
    int remove_ret = safe_remove_session(client_id_str, it->second.get());
    if (remove_ret != MQ_SUCCESS) {
      LOG_WARN("Failed to unregister handler, session retained: {} (error: {})", client_id_str,
               remove_ret);
      ret = remove_ret;
    } else {
      sessions_.erase(it);
      if (handler_count_.load(std::memory_order_relaxed) > 0) {
        handler_count_.fetch_sub(1, std::memory_order_relaxed);
      }
      LOG_DEBUG("Handler unregistered from thread: {} (remaining sessions: {})", client_id_str,
                sessions_.size());
      ret = MQ_SUCCESS;
    }
  }
  return ret;
}

int ThreadLocalSessionManager::safe_remove_session(const std::string& client_id, SessionInfo* info)
{
  int ret = 0;
  // 标记为无效和等待移除
  info->is_valid.store(false);
  info->pending_removal.store(true);
  // 协程安全的等待所有引用释放
  if (!info->wait_for_zero_refs(session_removal_timeout_ms_)) {
    LOG_WARN("Timeout waiting for session references during removal: {}", client_id);
    info->is_valid.store(true);
    info->pending_removal.store(false);
    ret = MQ_ERR_TIMEOUT_V2;
  } else {
    LOG_DEBUG("Session safely removed: {}", client_id);
    ret = MQ_SUCCESS;
  }
  return ret;
}

SafeHandlerRef ThreadLocalSessionManager::get_safe_handler(const MQTTString& client_id)
{
  if (!initialized_) {
    LOG_ERROR("ThreadLocalSessionManager not initialized");
    return SafeHandlerRef();  // 返回空引用
  }

  CoroLockGuard lock(&sessions_mutex_);

  std::string client_id_str = from_mqtt_string(client_id);
  auto it = sessions_.find(client_id_str);

  if (it != sessions_.end() && it->second->is_valid.load() && !it->second->pending_removal.load()) {
    return SafeHandlerRef(it->second.get());
  }

  return SafeHandlerRef();  // 返回空引用
}

void ThreadLocalSessionManager::set_queue_limits(uint32_t session_cap, uint32_t thread_cap)
{
  const uint32_t session = session_cap < 1 ? 1 : session_cap;
  const uint32_t thread = thread_cap < session ? session : thread_cap;
  session_cap_.store(session, std::memory_order_relaxed);
  thread_cap_.store(thread, std::memory_order_relaxed);
}

void ThreadLocalSessionManager::release_queued(std::shared_ptr<SessionQueueBudget>& budget)
{
  if (budget) {
    const uint32_t previous = budget->queued.fetch_sub(1, std::memory_order_acq_rel);
    if (previous > 0) {
      const uint32_t now = previous - 1;
      const uint32_t session_low = session_cap_.load(std::memory_order_relaxed) / 4;
      // 积压回到低水位才清 stall。只 CAS 一次，避免抹掉并发写入的新 EAGAIN。
      if (now <= session_low) {
        int64_t last = budget->last_stall_ms.load(std::memory_order_acquire);
        if (last != 0) {
          budget->last_stall_ms.compare_exchange_strong(
              last, static_cast<int64_t>(0), std::memory_order_release, std::memory_order_relaxed);
        }
        if (budget->send_blocked.load(std::memory_order_acquire) == 0) {
          budget->stall_started_ms.store(0, std::memory_order_release);
        }
      }
    }
  }
  queued_total_.fetch_sub(1, std::memory_order_acq_rel);
  budget.reset();
}

int ThreadLocalSessionManager::admit_queued(PendingMessageInfo& message)
{
  int ret = MQ_SUCCESS;
  if (!message.quota_held) {
    const uint32_t session_cap = session_cap_.load(std::memory_order_relaxed);
    const uint32_t thread_cap = thread_cap_.load(std::memory_order_relaxed);
    bool reserved_session = false;
    if (message.budget) {
      uint32_t queued = message.budget->queued.load(std::memory_order_relaxed);
      while (queued < session_cap &&
             !message.budget->queued.compare_exchange_weak(
                 queued, queued + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
      }
      if (queued >= session_cap) {
        ret = MQ_ERR_QUEUE_FULL;
      } else {
        reserved_session = true;
      }
    }
    if (MQ_SUCC(ret)) {
      size_t total = queued_total_.load(std::memory_order_relaxed);
      while (total < thread_cap &&
             !queued_total_.compare_exchange_weak(total, total + 1, std::memory_order_acq_rel,
                                                  std::memory_order_relaxed)) {
      }
      if (total >= thread_cap) {
        if (reserved_session) {
          message.budget->queued.fetch_sub(1, std::memory_order_acq_rel);
        }
        ret = MQ_ERR_QUEUE_FULL;
      }
    }
    if (MQ_SUCC(ret)) {
      message.quota_held = true;
      message.quota_owner = this;
      message.quota_release = &release_pending_quota;
    } else {
      // 发布线程会调用到目标线程的计数器。字段是 atomic，relaxed 只用于汇总。
      protocol_counters_.publish_target_rejects.fetch_add(1, std::memory_order_relaxed);
      log_queue_full("session or thread queue cap");
    }
  }
  return ret;
}

void ThreadLocalSessionManager::release_messages(std::deque<PendingMessage>& messages)
{
  messages.clear();
}

int ThreadLocalSessionManager::enqueue_message(const PendingMessage& message)
{
  int ret = MQ_SUCCESS;
  if (!initialized_) {
    LOG_ERROR("ThreadLocalSessionManager not initialized");
    ret = MQ_ERR_SESSION_MANAGER_NOT_READY;
  } else if (from_mqtt_string(message.get_target_client_id()).empty()) {
    LOG_ERROR("Target client ID cannot be empty");
    ret = MQ_ERR_PARAM_V2;
  } else {
    PendingMessage queued(message);
    if (MQ_FAIL(admit_queued(queued))) {
      ret = MQ_ERR_QUEUE_FULL;
    } else {
      {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        pending_messages_.push_back(std::move(queued));
        has_new_messages_.store(true);
        note_inbox_added(1);
      }

      new_message_cond_.signal();
      wake_dispatcher();

      LOG_DEBUG("Message enqueued for client: {} (queue size: {})",
                from_mqtt_string(message.get_target_client_id()), get_pending_message_count());
    }
  }

  return ret;
}

int ThreadLocalSessionManager::enqueue_shared_message(const SharedMessageContentPtr& content,
                                                      const MQTTString& target_client_id)
{
  return enqueue_shared_message(content, target_client_id, std::shared_ptr<SessionQueueBudget>());
}

int ThreadLocalSessionManager::enqueue_shared_message(
    const SharedMessageContentPtr& content, const MQTTString& target_client_id,
    const std::shared_ptr<SessionQueueBudget>& budget)
{
  int ret = MQ_SUCCESS;

  if (!content.is_valid()) {
    LOG_ERROR("Cannot enqueue invalid shared message content");
    ret = MQ_ERR_PARAM_V2;
  } else if (from_mqtt_string(target_client_id).empty()) {
    LOG_ERROR("Target client ID cannot be empty");
    ret = MQ_ERR_PARAM_V2;
  } else {
    PendingMessageInfo message_info(content, target_client_id);
    PendingMessage message(message_info);
    message.budget = budget;
    if (MQ_FAIL(admit_queued(message))) {
      ret = MQ_ERR_QUEUE_FULL;
    } else {
      {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        pending_messages_.push_back(std::move(message));
        has_new_messages_.store(true);
        note_inbox_added(1);
      }

      new_message_cond_.signal();
      wake_dispatcher();

      LOG_DEBUG("Shared message enqueued for client: {} (queue size: {})",
                from_mqtt_string(target_client_id), get_pending_message_count());
    }
  }

  return ret;
}

int ThreadLocalSessionManager::enqueue_shared_messages(
    const SharedMessageContentPtr& content, const std::vector<MQTTString>& target_client_ids,
    const std::vector<std::shared_ptr<SessionQueueBudget>>& budgets, uint32_t& rejected)
{
  int ret = 0;
  rejected = 0;

  if (!content.is_valid()) {
    LOG_ERROR("Cannot enqueue invalid shared message content");
    ret = MQ_ERR_PARAM_V2;
  } else if (target_client_ids.empty()) {
    LOG_DEBUG("Target client IDs list is empty, nothing to enqueue");
  } else {
    std::deque<PendingMessage> accepted;
    for (size_t i = 0; i < target_client_ids.size(); ++i) {
      const MQTTString& client_id = target_client_ids[i];
      if (from_mqtt_string(client_id).empty()) {
        LOG_WARN("Skipping empty client ID in batch enqueue");
      } else {
        PendingMessageInfo message_info(content, client_id);
        PendingMessage message(message_info);
        if (i < budgets.size()) {
          message.budget = budgets[i];
        }
        if (MQ_FAIL(admit_queued(message))) {
          ++rejected;
        } else {
          accepted.push_back(std::move(message));
        }
      }
    }
    ret = static_cast<int>(accepted.size());
    if (!accepted.empty()) {
      {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        size_t added = 0;
        while (!accepted.empty()) {
          pending_messages_.push_back(std::move(accepted.front()));
          accepted.pop_front();
          ++added;
        }
        has_new_messages_.store(true);
        note_inbox_added(added);
      }
      new_message_cond_.signal();
      wake_dispatcher();
      LOG_DEBUG("Shared messages enqueued for {} clients (queue size: {})", ret,
                get_pending_message_count());
    }
  }

  return ret;
}

int ThreadLocalSessionManager::enqueue_takeover(const std::string& client_id,
                                                MQTTProtocolHandler* newcomer,
                                                const std::shared_ptr<SessionTakeoverGate>& gate)
{
  int ret = MQ_SUCCESS;
  if (!initialized_) {
    ret = MQ_ERR_SESSION_MANAGER_NOT_READY;
  } else if (!gate) {
    ret = MQ_ERR_PARAM_V2;
  } else {
    SessionTakeoverRequest request;
    request.client_id = client_id;
    request.newcomer = newcomer;
    request.gate = gate;
    {
      std::lock_guard<std::mutex> lock(queue_mutex_);
      takeover_requests_.push(std::move(request));
      note_inbox_added(1);
    }
    wake_dispatcher();
    ret = MQ_SUCCESS;
  }
  return ret;
}

int ThreadLocalSessionManager::process_control_messages()
{
  int ret = 0;
  if (!initialized_) {
    ret = 0;
  } else {
    int processed = 0;
    while (true) {
      SessionTakeoverRequest request;
      {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (takeover_requests_.empty()) {
          break;
        }
        request = std::move(takeover_requests_.front());
        takeover_requests_.pop();
        note_inbox_removed(1);
      }

      if (!request.gate || !request.gate->arm()) {
        if (request.gate) {
          request.gate->done.store(true, std::memory_order_release);
        }
        processed++;
        continue;
      }
      SafeHandlerRef current = get_safe_handler(to_mqtt_string(request.client_id, allocator_));
      if (!current.is_valid() || current.get() == request.newcomer) {
        request.gate->done.store(true, std::memory_order_release);
      } else {
        current->request_session_takeover(request.gate);
      }
      processed++;
    }
    ret = processed;
  }
  return ret;
}

int ThreadLocalSessionManager::process_pending_messages(int max_process_count, int timeout_ms)
{
  // 如果队列为空，等待新消息
  if (get_pending_message_count() == 0) {
    bool has_message = false;
    int ret = wait_for_new_message(timeout_ms, has_message);
    if (MQ_FAIL(ret) || !has_message) {
      return -1;  // 超时或错误
    }
  }

  return internal_process_messages(max_process_count);
}

void ThreadLocalSessionManager::note_handler_not_found(const MQTTString& client_id, int worker_id)
{
  log_handler_not_found(client_id, worker_id);
}

void ThreadLocalSessionManager::flush_queue_full_reports()
{
  flush_queue_full_log();
  flush_dispatch_fail_log();
  flush_dispatch_defer_log();
  flush_handler_not_found_log();
}

void ThreadLocalSessionManager::note_inbox_added(size_t count)
{
  if (count != 0) {
    inbox_count_.fetch_add(count, std::memory_order_release);
  }
}

void ThreadLocalSessionManager::note_inbox_removed(size_t count)
{
  if (count != 0) {
    inbox_count_.fetch_sub(count, std::memory_order_release);
  }
}

void ThreadLocalSessionManager::wake_dispatcher()
{
  if (thread_id_ == std::this_thread::get_id()) {
    dispatch_cond_.signal();
  } else {
    (void)dispatch_notifier_.notify();
  }
}

void ThreadLocalSessionManager::wake_dispatcher_from_eventloop()
{
  if (!dispatch_blocked_) {
    (void)dispatch_notifier_.notify();
  }
}

void ThreadLocalSessionManager::on_worker_capacity_freed()
{
  if (dispatch_blocked_) {
    dispatch_blocked_ = false;
    wake_dispatcher();
  }
}

void ThreadLocalSessionManager::on_send_task_done(size_t worker_id, WorkerSendTask& task)
{
  if (task.quota_held) {
    task.quota_held = false;
    task.quota_owner = NULL;
    release_queued(task.budget);
  }
  const std::string& key = task.backlog_key;
  std::unordered_map<std::string, ClientBacklog>::iterator found = backlogs_.find(key);
  if (found != backlogs_.end()) {
    ClientBacklog& backlog = found->second;
    if (backlog.in_worker > 0) {
      --backlog.in_worker;
    }
    if (!backlog.messages.empty() && !backlog.ready && !backlog.worker_blocked &&
        backlog.in_worker < kMaxInWorkerPerClient) {
      ready_clients_.push_back(key);
      backlog.ready = true;
    }
    if (backlog.messages.empty() && backlog.in_worker == 0) {
      backlogs_.erase(found);
    }
  }
  if (worker_id < blocked_by_worker_.size() && !blocked_by_worker_[worker_id].empty()) {
    std::vector<std::string> blocked;
    blocked.swap(blocked_by_worker_[worker_id]);
    for (size_t i = 0; i < blocked.size(); ++i) {
      std::unordered_map<std::string, ClientBacklog>::iterator waiting = backlogs_.find(blocked[i]);
      if (waiting != backlogs_.end()) {
        waiting->second.worker_blocked = false;
        if (!waiting->second.messages.empty() && !waiting->second.ready &&
            waiting->second.in_worker < kMaxInWorkerPerClient) {
          ready_clients_.push_back(blocked[i]);
          waiting->second.ready = true;
        }
      }
    }
  }
  if (dispatch_blocked_) {
    dispatch_blocked_ = false;
    wake_dispatcher();
  }
}

void ThreadLocalSessionManager::start_dispatcher()
{
  int ret = dispatch_notifier_.init();
  if (MQ_FAIL(ret)) {
    LOG_ERROR("Failed to init dispatch notifier: {}", ret);
  } else {
    dispatcher_task_ = runtime::current_runtime().spawn(dispatcher_entry, this, 128 * 1024);
    if (!dispatcher_task_.is_valid()) {
      LOG_ERROR("Failed to spawn dispatch coroutine");
      dispatch_notifier_.destroy();
    } else {
      dispatch_bridge_task_ =
          runtime::current_runtime().spawn(dispatch_bridge_entry, this, 128 * 1024);
      if (!dispatch_bridge_task_.is_valid()) {
        LOG_ERROR("Failed to spawn dispatch bridge coroutine");
        dispatcher_stop_.store(true, std::memory_order_release);
        dispatch_cond_.signal();
        if (dispatcher_task_.join(1000) != 0) {
          LOG_WARN("Dispatch coroutine did not stop before timeout; detaching task");
        }
        dispatcher_task_.release();
        dispatcher_stop_.store(false, std::memory_order_release);
        dispatch_notifier_.destroy();
      } else {
        dispatcher_running_.store(true, std::memory_order_release);
      }
    }
  }
}

void ThreadLocalSessionManager::stop_dispatcher()
{
  dispatcher_stop_.store(true, std::memory_order_release);
  dispatch_cond_.signal();
  (void)dispatch_notifier_.notify();
  const bool on_owner_thread = (thread_id_ == std::this_thread::get_id());
  if (!on_owner_thread) {
    dispatcher_task_.release();
    dispatch_bridge_task_.release();
    LOG_WARN("Dispatch coroutine stopped from a foreign thread; task was detached");
  } else {
    if (dispatcher_task_.is_valid() && dispatcher_task_.join(1000) != 0) {
      LOG_WARN("Dispatch coroutine did not stop before timeout; detaching task");
    }
    dispatcher_task_.release();
    if (dispatch_bridge_task_.is_valid() && dispatch_bridge_task_.join(1000) != 0) {
      LOG_WARN("Dispatch bridge coroutine did not stop before timeout; detaching task");
    }
    dispatch_bridge_task_.release();
  }
  dispatch_notifier_.destroy();
}

void* ThreadLocalSessionManager::dispatcher_entry(void* arg)
{
  ThreadLocalSessionManager* self = static_cast<ThreadLocalSessionManager*>(arg);
  if (self != NULL) {
    self->dispatcher_main();
  }
  return NULL;
}

void* ThreadLocalSessionManager::dispatch_bridge_entry(void* arg)
{
  ThreadLocalSessionManager* self = static_cast<ThreadLocalSessionManager*>(arg);
  if (self != NULL) {
    self->dispatch_bridge_main();
  }
  return NULL;
}

void ThreadLocalSessionManager::dispatch_bridge_main()
{
  // eventfd 只能有一个等待者。桥接协程把它转成同线程条件变量信号。
  while (!dispatcher_stop_.load(std::memory_order_acquire)) {
    (void)dispatch_notifier_.wait(-1);
    if (dispatcher_stop_.load(std::memory_order_acquire)) {
      break;
    }
    dispatch_cond_.signal();
  }
}

void ThreadLocalSessionManager::dispatcher_main()
{
  int busy_rounds = 0;
  while (!dispatcher_stop_.load(std::memory_order_acquire)) {
    if (!has_inbox_work() && backlog_messages_ == 0) {
      (void)dispatch_cond_.wait(kDispatcherIdleWaitMs);
    }
    if (dispatcher_stop_.load(std::memory_order_acquire)) {
      break;
    }
    (void)process_control_messages();
    (void)process_pending_messages_nowait(kDispatchBatch);
    const bool inbox = has_inbox_work();
    const bool ready = !ready_clients_.empty();
    if (inbox || ready) {
      // 还有跨线程新消息，或还能继续派。连续几轮后再让出，给同线程读协程机会。
      // 每轮都走 eventfd 会拖慢扇出。不置 dispatch_blocked_，worker 不会把分发器加回当前 active
      // 列表。
      dispatch_blocked_ = false;
      ++busy_rounds;
      // 单线程时读协程和分发器共用事件循环，每轮让出。多线程扇出连续几轮再让出。
      const int yield_rounds =
          GlobalSessionManagerInstance::instance().registered_thread_count() <= 1
              ? 1
              : kDispatchYieldRounds;
      if (busy_rounds >= yield_rounds) {
        busy_rounds = 0;
        yield_to_event_loop(kDispatcherIdleWaitMs);
      }
    } else if (backlog_messages_ != 0) {
      // 在途已到每个客户端的上限，且没有新的入站。等 worker 完成后再派。
      busy_rounds = 0;
      dispatch_blocked_ = true;
      (void)dispatch_cond_.wait(kDispatcherIdleWaitMs);
      dispatch_blocked_ = false;
    } else {
      busy_rounds = 0;
      dispatch_blocked_ = false;
    }
  }
}

int ThreadLocalSessionManager::process_pending_messages_nowait(int max_process_count)
{
  int ret = 0;
  if (!worker_pool_ || !worker_pool_->is_running()) {
    LOG_WARN("Worker pool not available, falling back to direct processing");
    ret = internal_process_messages(max_process_count);
  } else {
    if (max_process_count <= 0) {
      ret = 0;
    } else {
      const size_t workers = worker_pool_->worker_count();
      if (blocked_by_worker_.size() != workers) {
        blocked_by_worker_.assign(workers, std::vector<std::string>());
      }
      {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (!pending_messages_.empty()) {
          const size_t taken = pending_messages_.size();
          inbox_swap_.swap(pending_messages_);
          note_inbox_removed(taken);
          has_new_messages_.store(false);
        }
      }
      const int64_t now_ms = steady_ms_now();
      for (size_t i = 0; i < inbox_swap_.size(); ++i) {
        PendingMessage incoming = std::move(inbox_swap_[i]);
        const std::string key = from_mqtt_string(incoming.target_client_id);
        ClientBacklog& backlog = backlogs_[key];
        backlog.messages.push_back(std::move(incoming));
        ++backlog_messages_;
        if (!backlog.ready && !backlog.worker_blocked &&
            backlog.in_worker < kMaxInWorkerPerClient) {
          ready_clients_.push_back(key);
          backlog.ready = true;
        }
      }
      inbox_swap_.clear();

      int dispatched_count = 0;
      while (dispatched_count < max_process_count && !ready_clients_.empty()) {
        const std::string key = ready_clients_.front();
        ready_clients_.pop_front();
        std::unordered_map<std::string, ClientBacklog>::iterator found = backlogs_.find(key);
        if (found == backlogs_.end()) {
          continue;
        }
        ClientBacklog& backlog = found->second;
        backlog.ready = false;
        const uint32_t room = backlog.in_worker >= kMaxInWorkerPerClient
                                  ? 0
                                  : kMaxInWorkerPerClient - backlog.in_worker;
        uint32_t burst = kDispatchBurstPerClient;
        if (backlog.messages.size() < burst) {
          burst = static_cast<uint32_t>(backlog.messages.size());
        }
        if (room < burst) {
          burst = room;
        }
        bool blocked = false;
        uint32_t sent = 0;
        while (sent < burst && !backlog.messages.empty() && !blocked) {
          PendingMessage& message = backlog.messages.front();
          const bool qos0_stale = message.content.is_valid() && message.get_qos() == 0 &&
                                  (now_ms - steady_ms_at(message.enqueue_time)) > kQos0FreshnessMs;
          if (worker_pool_->free_capacity_for(message.target_client_id) == 0) {
            const size_t worker_id = worker_pool_->worker_index_for(message.target_client_id);
            if (!backlog.worker_blocked && worker_id < blocked_by_worker_.size()) {
              blocked_by_worker_[worker_id].push_back(key);
              backlog.worker_blocked = true;
            }
            log_dispatch_deferred(message.target_client_id);
            blocked = true;
          } else if (qos0_stale) {
            protocol_counters_.publish_target_rejects.fetch_add(1, std::memory_order_relaxed);
            backlog.messages.pop_front();
            if (backlog_messages_ > 0) {
              --backlog_messages_;
            }
          } else {
            WorkerSendTask task(message);
            const int submit_result = worker_pool_->submit_task(task);
            if (submit_result == MQ_SUCCESS) {
              backlog.messages.pop_front();
              if (backlog_messages_ > 0) {
                --backlog_messages_;
              }
              ++backlog.in_worker;
              ++dispatched_count;
              ++sent;
            } else if (submit_result == MQ_ERR_TIMEOUT_V2) {
              message.quota_held = task.quota_held;
              message.quota_owner = task.quota_owner;
              task.quota_held = false;
              task.quota_owner = NULL;
              const size_t worker_id = worker_pool_->worker_index_for(message.target_client_id);
              if (!backlog.worker_blocked && worker_id < blocked_by_worker_.size()) {
                blocked_by_worker_[worker_id].push_back(key);
                backlog.worker_blocked = true;
              }
              log_dispatch_fail(message.target_client_id);
              blocked = true;
            } else {
              log_dispatch_fail(message.target_client_id);
              backlog.messages.pop_front();
              if (backlog_messages_ > 0) {
                --backlog_messages_;
              }
            }
          }
        }
        if (!backlog.messages.empty() && !backlog.worker_blocked &&
            backlog.in_worker < kMaxInWorkerPerClient) {
          ready_clients_.push_back(key);
          backlog.ready = true;
        } else if (backlog.messages.empty() && backlog.in_worker == 0) {
          backlogs_.erase(found);
        }
      }
      if (dispatched_count > 0) {
        LOG_DEBUG("Dispatched {} messages to worker pool in thread", dispatched_count);
      }
      ret = dispatched_count;
    }
  }
  return ret;
}

int ThreadLocalSessionManager::wait_for_new_message(int timeout_ms, bool& has_message)
{
  int ret = MQ_SUCCESS;

  if (has_new_messages_.load()) {
    has_message = true;  // 已经有新消息
  } else {
    // 使用协程信号量等待新消息
    int result = new_message_cond_.wait(timeout_ms);
    if (result == 0) {
      has_message = has_new_messages_.load();
    } else if (result == -1) {
      has_message = false;
      ret = MQ_ERR_TIMEOUT_V2;
    } else {
      has_message = false;
      ret = MQ_ERR_INTERNAL;
    }
  }

  return ret;
}

int ThreadLocalSessionManager::internal_process_messages(int max_process_count)
{
  if (max_process_count < 0) {
    max_process_count = 0;  // 0表示处理所有
  }

  int processed_count = 0;

  while (processed_count != max_process_count) {
    PendingMessage message(PublishPacket{}, MQTTString(), MQTTString());
    bool has_message = false;

    // 从队列中取出一个消息
    {
      std::lock_guard<std::mutex> lock(queue_mutex_);
      if (!pending_messages_.empty()) {
        message = std::move(pending_messages_.front());
        pending_messages_.pop_front();
        note_inbox_removed(1);
        has_message = true;

        // 如果队列空了，重置新消息标志
        if (pending_messages_.empty()) {
          has_new_messages_.store(false);
        }
      }
    }

    if (!has_message) {
      break;  // 队列为空
    }

    // 安全处理消息 - 使用SafeHandlerRef避免Use-After-Free
    SafeHandlerRef safe_handler = get_safe_handler(message.target_client_id);
    if (safe_handler.is_valid() && is_handler_valid(safe_handler.get())) {
      // 获取session专属锁，实现细粒度并发控制
      std::string client_id_str = from_mqtt_string(message.target_client_id);
      SessionInfo* session_info = nullptr;

      {
        CoroLockGuard session_lookup_lock(&sessions_mutex_);
        auto it = sessions_.find(client_id_str);
        if (it != sessions_.end() && it->second && it->second->is_valid.load()) {
          session_info = it->second.get();
        }
      }

      if (session_info) {
        // 使用session专属锁，避免阻塞其他session的处理
        CoroLockGuard handler_lock(&session_info->session_mutex);

        // TODO: 将消息信息传递给 MQTT handler 进行实际发送
        // handler负责packet_id管理和PublishPacket生成，这里只传递消息基本信息
        // safe_handler->send_message(message.get_topic(), message.get_payload(),
        //                           message.get_qos(), message.get_retain(),
        //                           message.is_dup(), message.get_properties());
        processed_count++;

        LOG_DEBUG("Message processed for client: {} (topic: {}, payload size: {})", client_id_str,
                  from_mqtt_string(message.get_topic()), message.get_payload_size());
      } else {
        LOG_WARN("Session not found or invalid for client: {}", client_id_str);
      }
    } else {
      note_handler_not_found(message.target_client_id);
    }
    // SafeHandlerRef析构时自动释放引用计数
  }

  if (processed_count > 0) {
    LOG_DEBUG("Processed {} pending messages in thread", processed_count);
  }

  return processed_count;
}

size_t ThreadLocalSessionManager::get_handler_count() const
{
  return handler_count_.load(std::memory_order_relaxed);
}

size_t ThreadLocalSessionManager::get_pending_message_count() const
{
  std::lock_guard<std::mutex> lock(queue_mutex_);
  return pending_messages_.size();
}

std::vector<MQTTString> ThreadLocalSessionManager::get_all_client_ids() const
{
  CoroLockGuard lock(&sessions_mutex_);

  std::vector<MQTTString> client_ids;
  client_ids.reserve(sessions_.size());

  for (const std::pair<const std::string, std::unique_ptr<SessionInfo>>& session : sessions_) {
    if (session.second->is_valid.load() && is_handler_valid(session.second->handler)) {
      client_ids.push_back(to_mqtt_string(session.first, nullptr));
    }
  }

  return client_ids;
}

int ThreadLocalSessionManager::cleanup_invalid_handlers()
{
  CoroLockGuard lock(&sessions_mutex_);

  int cleaned_count = 0;
  auto it = sessions_.begin();

  while (it != sessions_.end()) {
    if (!is_handler_valid(it->second->handler)) {
      LOG_INFO("Cleaning up invalid handler: {}", it->first);

      // 引用未归零时跳过擦除，避免 UAF
      int remove_ret = safe_remove_session(it->first, it->second.get());
      if (remove_ret != MQ_SUCCESS) {
        ++it;
        continue;
      }
      it = sessions_.erase(it);
      if (handler_count_.load(std::memory_order_relaxed) > 0) {
        handler_count_.fetch_sub(1, std::memory_order_relaxed);
      }
      cleaned_count++;
    } else {
      ++it;
    }
  }

  if (cleaned_count > 0) {
    LOG_INFO("Cleaned up {} invalid handlers in thread (remaining: {})", cleaned_count,
             sessions_.size());
  }

  return cleaned_count;
}

int ThreadLocalSessionManager::configure_worker_pool(size_t worker_count, size_t max_queue_size)
{
  int ret = 0;
  if (worker_pool_ && worker_pool_->is_running()) {
    worker_pool_->stop();
  }
  worker_pool_.reset(new SendWorkerPool(worker_count, max_queue_size));
  worker_pool_->set_session_manager(this);
  int result = worker_pool_->start();
  if (result != MQ_SUCCESS) {
    LOG_ERROR("Failed to start worker pool: {}", result);
    worker_pool_.reset();
    ret = result;
  } else {
    LOG_INFO("Worker pool configured with {} workers, max queue size: {}", worker_count,
             max_queue_size);
    ret = MQ_SUCCESS;
  }
  return ret;
}

SendWorkerPool::Statistics ThreadLocalSessionManager::get_worker_statistics() const
{
  SendWorkerPool::Statistics ret{};
  if (worker_pool_) {
    ret = worker_pool_->get_statistics();
  } else {
    SendWorkerPool::Statistics empty_stats = {};
    ret = std::move(empty_stats);
  }
  return ret;
}

bool ThreadLocalSessionManager::is_handler_valid(MQTTProtocolHandler* handler) const
{
  return handler && handler->is_connected();
}

//==============================================================================
// GlobalSessionManager实现 - 高性能无锁优化版本
//==============================================================================

// 线程本地缓存定义
thread_local GlobalSessionManager* GlobalSessionManager::cached_manager_owner_ = nullptr;
thread_local ThreadLocalSessionManager* GlobalSessionManager::cached_thread_manager_ = nullptr;

GlobalSessionManager::GlobalSessionManager()
    : state_(ManagerState::INITIALIZING),
      event_forwarding_service_(nullptr),
      server_id_(MQTTStrAllocator(nullptr))
{
  registered_thread_count_.store(0, std::memory_order_relaxed);
  // 初始化全局分配器
  MQTTAllocator* root_allocator = MQTTMemoryManager::get_instance().get_root_allocator();
  global_allocator_ = root_allocator->get_child("global_session_manager");
  if (!global_allocator_) {
    global_allocator_ = root_allocator->create_child("global_session_manager",
                                                     MQTTMemoryTag::MEM_TAG_SESSION_MANAGER, 0);
  }
  if (!global_allocator_) {
    // Fallback: avoid null dereference in tests that create/destroy managers repeatedly.
    global_allocator_ = root_allocator;
    LOG_WARN(
        "Failed to create/find global_session_manager allocator, falling back to root allocator");
  }

  // TODO: 简化容器初始化，去除复杂的STL分配器
  // 容器使用默认分配器，后期可以优化

  // 初始化消息内容缓存管理器
  message_cache_.reset(new MessageContentCache());

  // 为主题匹配树创建专用的allocator
  MQTTAllocator* topic_tree_allocator = global_allocator_->get_child("topic_tree");
  if (!topic_tree_allocator) {
    topic_tree_allocator =
        global_allocator_->create_child("topic_tree", MQTTMemoryTag::MEM_TAG_TOPIC_TREE, 0);
  }
  if (!topic_tree_allocator) {
    topic_tree_allocator = global_allocator_;
    LOG_WARN("Failed to create/find topic_tree allocator, using global allocator");
  }

  // 初始化高性能主题匹配树
  topic_tree_.reset(new ConcurrentTopicTree(topic_tree_allocator));

  MQTTAllocator* retain_allocator = global_allocator_->get_child("retain_store");
  if (!retain_allocator) {
    retain_allocator =
        global_allocator_->create_child("retain_store", MQTTMemoryTag::MEM_TAG_RETAIN, 0);
  }
  if (!retain_allocator) {
    retain_allocator = global_allocator_;
    LOG_WARN("Failed to create/find retain_store allocator, using global allocator");
  }
  retain_store_.reset(new RetainStore(retain_allocator));
  if (retain_config_.max_payload_bytes == 0) {
    retain_config_.max_payload_bytes = 1024 * 1024;
  }

  // 初始化服务器ID为空，由外部设置
  server_id_ = MQTTString(MQTTStrAllocator(global_allocator_));

  LOG_INFO(
      "GlobalSessionManager initialized with high-performance lock-free architecture and topic "
      "tree using allocator: {}",
      global_allocator_->get_id());
}

GlobalSessionManager::~GlobalSessionManager()
{
  // 使用写锁清理所有数据
  WriteLockGuard managers_lock(managers_mutex_);
  WriteLockGuard client_lock(client_index_mutex_);

  thread_managers_.clear();
  thread_manager_array_.clear();
  client_to_manager_.clear();

  // 保留消息持有保留分配器上的内容，必须先于分配器释放。
  retain_store_.reset();

  // 清理消息缓存
  message_cache_.reset();

  // 清理主题匹配树
  topic_tree_.reset();

  if (global_allocator_ && global_allocator_->get_parent()) {
    global_allocator_->get_parent()->remove_child(global_allocator_->get_id());
    global_allocator_ = nullptr;
  }

  // 清理当前线程上的缓存，避免跨实例悬空指针
  if (cached_manager_owner_ == this) {
    cached_manager_owner_ = nullptr;
    cached_thread_manager_ = nullptr;
  }

  LOG_INFO("GlobalSessionManager destroyed, all managers cleared");
}

int GlobalSessionManager::pre_register_threads(size_t thread_count, size_t reserve_client_count)
{
  int ret = 0;
  if (state_.load() != ManagerState::INITIALIZING) {
    LOG_ERROR("pre_register_threads can only be called in INITIALIZING state");
    ret = MQ_ERR_INVALID_STATE;
  } else {
    WriteLockGuard managers_lock(managers_mutex_);
    WriteLockGuard client_lock(client_index_mutex_);
    // 预分配容量以避免重新分配
    thread_managers_.reserve(thread_count);
    thread_manager_array_.reserve(thread_count);
    client_to_manager_.reserve(reserve_client_count);
    state_.store(ManagerState::REGISTERING);
    LOG_INFO("Pre-registered capacity for {} threads and {} clients", thread_count,
             reserve_client_count);
    ret = MQ_SUCCESS;
  }
  return ret;
}

ThreadLocalSessionManager* GlobalSessionManager::register_thread_manager(std::thread::id thread_id)
{
  ThreadLocalSessionManager* ret = NULL;
  if (state_.load() != ManagerState::REGISTERING) {
    LOG_ERROR("register_thread_manager can only be called in REGISTERING state");
    ret = nullptr;
  } else {
    WriteLockGuard lock(managers_mutex_);
    // 检查是否已经注册
    auto it = thread_managers_.find(thread_id);
    if (it != thread_managers_.end()) {
      LOG_WARN("Thread manager already registered for thread: {}",
               std::hash<std::thread::id>{}(thread_id));
      claim_retained_seed(it->second->protocol_counters());
      ret = it->second.get();
    } else {
      // 为每个线程创建专用的allocator
      MQTTAllocator* thread_allocator = global_allocator_->create_child(
          "thread_" + std::to_string(std::hash<std::thread::id>{}(thread_id)),
          MQTTMemoryTag::MEM_TAG_SESSION_MANAGER, 0);
      // 创建新的线程管理器
      std::unique_ptr<ThreadLocalSessionManager> manager(
          new ThreadLocalSessionManager(thread_id, thread_allocator));
      ThreadLocalSessionManager* manager_ptr = manager.get();
      // 初始化线程管理器
      int init_result = manager_ptr->init();
      if (init_result != MQ_SUCCESS) {
        LOG_ERROR("Failed to initialize ThreadLocalSessionManager for thread: {}",
                  std::hash<std::thread::id>{}(thread_id));
        ret = nullptr;
      } else {
        manager_ptr->set_queue_limits(session_cap_, thread_cap_);
        thread_managers_[thread_id] = std::move(manager);
        thread_manager_array_.push_back(manager_ptr);
        registered_thread_count_.store(thread_manager_array_.size(), std::memory_order_release);
        claim_retained_seed(manager_ptr->protocol_counters());
        // 设置线程本地缓存
        cached_manager_owner_ = this;
        cached_thread_manager_ = manager_ptr;
        LOG_INFO("Registered thread manager for thread: {} (total: {})",
                 std::hash<std::thread::id>{}(thread_id), thread_managers_.size());
        ret = manager_ptr;
      }
    }
  }
  return ret;
}

int GlobalSessionManager::finalize_thread_registration()
{
  int ret = 0;
  if (state_.load() != ManagerState::REGISTERING) {
    LOG_ERROR("finalize_thread_registration can only be called in REGISTERING state");
    ret = MQ_ERR_INVALID_STATE;
  } else {
    state_.store(ManagerState::RUNNING);
    LOG_INFO("Thread registration finalized, switched to RUNNING mode with {} threads",
             thread_managers_.size());
    ret = MQ_SUCCESS;
  }
  return ret;
}

ProtocolCounters* GlobalSessionManager::current_thread_counters()
{
  ProtocolCounters* ret = NULL;
  if (cached_manager_owner_ == this && cached_thread_manager_) {
    ret = &cached_thread_manager_->protocol_counters();
  } else if (state_.load() != ManagerState::RUNNING) {
    ret = nullptr;
  } else {
    ThreadLocalSessionManager* local = get_thread_manager();
    ret = local ? &local->protocol_counters() : nullptr;
  }
  return ret;
}

void GlobalSessionManager::note_publish_received(uint64_t payload_bytes)
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->publish_received.fetch_add(1, std::memory_order_relaxed);
    counters->publish_received_bytes.fetch_add(payload_bytes, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_publish_sent(uint64_t payload_bytes)
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->publish_sent.fetch_add(1, std::memory_order_relaxed);
    counters->publish_sent_bytes.fetch_add(payload_bytes, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_bytes_received(uint64_t bytes)
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->bytes_received.fetch_add(bytes, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_bytes_sent(uint64_t bytes)
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->bytes_sent.fetch_add(bytes, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_connect_timeout()
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->connect_timeouts.fetch_add(1, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_keepalive_timeout()
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->keepalive_timeouts.fetch_add(1, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_session_takeover()
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->session_takeovers.fetch_add(1, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_malformed_disconnect()
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->malformed_packet_disconnects.fetch_add(1, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_outbound_packet_size_drop()
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->outbound_packet_size_drops.fetch_add(1, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_inflight_window_delay()
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->inflight_window_delays.fetch_add(1, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_will_published()
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->wills_published.fetch_add(1, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_will_rejected()
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->wills_rejected.fetch_add(1, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::set_retain_config(const RetainConfig& config)
{
  retain_config_ = config;
  if (retain_config_.max_payload_bytes == 0) {
    retain_config_.max_payload_bytes = 1024 * 1024;
  }
}

void GlobalSessionManager::apply_queue_limits_locked()
{
  for (size_t i = 0; i < thread_manager_array_.size(); ++i) {
    if (thread_manager_array_[i] != NULL) {
      thread_manager_array_[i]->set_queue_limits(session_cap_, thread_cap_);
    }
  }
}

void GlobalSessionManager::set_queue_config(uint32_t max_per_session, uint32_t max_per_thread,
                                            int wait_ms)
{
  uint32_t session_cap = max_per_session < 1 ? 1 : max_per_session;
  const size_t retain_floor = retain_config_.max_deliver_per_subscribe;
  if (retain_floor > session_cap) {
    LOG_WARN(
        "mqtt.max_queued_messages_per_session ({}) is below retain.max_deliver_per_subscribe ({}); "
        "using the latter",
        session_cap, retain_floor);
    session_cap = retain_floor > 0xffffffffu ? 0xffffffffu : static_cast<uint32_t>(retain_floor);
  }
  uint32_t thread_cap = max_per_thread < session_cap ? session_cap : max_per_thread;
  int wait = wait_ms;
  if (wait < 0) {
    wait = 0;
  } else if (wait > 5000) {
    wait = 5000;
  }
  session_cap_ = session_cap;
  thread_cap_ = thread_cap;
  session_high_ = static_cast<uint32_t>((static_cast<uint64_t>(session_cap_) * 3) / 4);
  session_low_ = session_cap_ / 4;
  backpressure_wait_ms_ = wait;
  WriteLockGuard lock(managers_mutex_);
  apply_queue_limits_locked();
}

void GlobalSessionManager::note_publish_backpressure(uint64_t waits, uint64_t wait_ms)
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters != NULL) {
    if (waits != 0) {
      counters->publish_backpressure_waits.fetch_add(waits, std::memory_order_relaxed);
    }
    if (wait_ms != 0) {
      counters->publish_backpressure_wait_ms.fetch_add(wait_ms, std::memory_order_relaxed);
    }
  }
}

void GlobalSessionManager::account_retained_result(const RetainWriteResult& result)
{
  // 恢复发生在事件线程注册之前。条数和字节只记在有符号总量上；
  // 监控汇总会用总量覆盖线程计数，种子里的条数重启后看不见。
  note_retained_delta(result.message_delta, result.byte_delta);
  if (!(result.kind != RetainWriteResult::Rejected)) {
    ProtocolCounters* counters = current_thread_counters();
    if (counters) {
      counters->retained_not_stored.fetch_add(1, std::memory_order_relaxed);
    } else {
      retained_seed_not_stored_.fetch_add(1, std::memory_order_relaxed);
    }
  }
}

void GlobalSessionManager::claim_retained_seed(ProtocolCounters& counters)
{
  const int64_t messages = retained_seed_messages_.exchange(0, std::memory_order_relaxed);
  const int64_t bytes = retained_seed_bytes_.exchange(0, std::memory_order_relaxed);
  const uint64_t rejected = retained_seed_not_stored_.exchange(0, std::memory_order_relaxed);
  if (messages != 0) {
    counters.retained_messages.fetch_add(static_cast<uint64_t>(messages),
                                         std::memory_order_relaxed);
  }
  if (bytes != 0) {
    counters.retained_bytes.fetch_add(static_cast<uint64_t>(bytes), std::memory_order_relaxed);
  }
  if (rejected != 0) {
    counters.retained_not_stored.fetch_add(rejected, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_retained_delta(int64_t messages, int64_t bytes)
{
  // 恢复发生在事件线程注册之前。记在有符号总量上，避免后来的负增量把未初始化的计数绕回。
  if (messages != 0) {
    retained_gauge_messages_.fetch_add(messages, std::memory_order_relaxed);
  }
  if (bytes != 0) {
    retained_gauge_bytes_.fetch_add(bytes, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_retained_not_stored()
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->retained_not_stored.fetch_add(1, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_retained_delivery_truncated()
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->retained_delivery_truncated.fetch_add(1, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_publish_quota_nack()
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->publish_quota_nacks.fetch_add(1, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_publish_quota_acked_v3()
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters) {
    counters->publish_quota_acked_v3.fetch_add(1, std::memory_order_relaxed);
  }
}

void GlobalSessionManager::note_publish_target_rejects(uint64_t count)
{
  ProtocolCounters* counters = current_thread_counters();
  if (counters && count != 0) {
    counters->publish_target_rejects.fetch_add(count, std::memory_order_relaxed);
  }
}

RetainReplayGuard::RetainReplayGuard(std::atomic<uint32_t>* flag) : flag_(nullptr)
{
  for (;;) {
    uint32_t expected = 0;
    if (flag->compare_exchange_strong(expected, 1, std::memory_order_acquire,
                                      std::memory_order_relaxed)) {
      flag_ = flag;
      return;
    }
    runtime::current_runtime().wait(-1, 0, 1);
  }
}

RetainReplayGuard GlobalSessionManager::lock_retain_replay()
{
  return RetainReplayGuard(&retain_replay_flag_);
}

void GlobalSessionManager::rollback_retained(const std::string& topic, bool had_previous,
                                             const RetainedCopy& previous,
                                             const SharedMessageContent* installed)
{
  if (!retain_store_)
    return;
  RetainedCopy current;
  const bool present = retain_store_->peek(topic, current, std::chrono::steady_clock::now());
  if (installed) {
    if (!present || current.content.get() != installed)
      return;
  } else if (present) {
    return;
  }
  if (had_previous) {
    const RetainWriteResult restored = retain_store_->install(previous);
    note_retained_delta(restored.message_delta, restored.byte_delta);
  } else {
    const RetainWriteResult removed = retain_store_->remove(topic);
    note_retained_delta(removed.message_delta, removed.byte_delta);
  }
}

RetainMatchResult GlobalSessionManager::match_retained(const std::string& filter)
{
  RetainMatchResult matched;
  if (!retain_available_ || !retain_store_ || filter.empty())
    return matched;
  matched = retain_store_->match(filter, retain_config_.max_deliver_per_subscribe,
                                 std::chrono::steady_clock::now());
  note_retained_delta(matched.message_delta, matched.byte_delta);
  if (matched.truncated)
    note_retained_delivery_truncated();
  return matched;
}

void GlobalSessionManager::configure_persistence(const PersistenceConfig& config)
{
  if (config.enabled) {
    durable_store_.reset(new DurableStore(config));
    // 监听打开之前恢复。configure_persistence 在 server.start 之前调用。
    restore_retained_messages();
  }
}

void GlobalSessionManager::restore_retained_messages()
{
  if (!(!retain_available_ || !durable_store_ || !retain_store_)) {
    const std::vector<DurableStore::RetainedMessage> stored = durable_store_->retained_messages();
    MQTTAllocator restore_allocator("retain_restore", MQTTMemoryTag::MEM_TAG_RETAIN, 0);
    const int64_t now_ms = DurableStore::now_ms();
    for (size_t i = 0; i < stored.size(); ++i) {
      const DurableStore::RetainedMessage& item = stored[i];
      PublishPacket packet(&restore_allocator);
      packet.type = PacketType::PUBLISH;
      packet.topic_name = to_mqtt_string(item.topic, &restore_allocator);
      std::vector<uint8_t> bytes(item.payload.begin(), item.payload.end());
      packet.payload = to_mqtt_bytes(bytes, &restore_allocator);
      packet.qos = item.qos;
      packet.retain = true;
      packet.dup = false;
      if (item.properties.payload_format_indicator != 0) {
        packet.properties.payload_format_indicator = item.properties.payload_format_indicator;
      }
      packet.properties.content_type =
          to_mqtt_string(item.properties.content_type, &restore_allocator);
      packet.properties.response_topic =
          to_mqtt_string(item.properties.response_topic, &restore_allocator);
      if (!item.properties.correlation_data.empty()) {
        packet.properties.correlation_data.assign(item.properties.correlation_data.begin(),
                                                  item.properties.correlation_data.end());
      }
      for (size_t p = 0; p < item.properties.user_properties.size(); ++p) {
        packet.properties.user_properties.emplace_back(
            to_mqtt_string(item.properties.user_properties[p].first, &restore_allocator),
            to_mqtt_string(item.properties.user_properties[p].second, &restore_allocator));
      }
      if (item.expires_ms > now_ms) {
        const int64_t remain_ms = item.expires_ms - now_ms;
        const uint32_t seconds = static_cast<uint32_t>((remain_ms + 999) / 1000);
        packet.properties.has_message_expiry_interval = true;
        packet.properties.message_expiry_interval = seconds == 0 ? 1 : seconds;
      }
      const RetainWriteResult result =
          retain_store_->store(packet, to_mqtt_string(item.sender, &restore_allocator),
                               retain_config_, std::chrono::steady_clock::now());
      account_retained_result(result);
      if (result.kind == RetainWriteResult::Rejected && result.warn) {
        LOG_WARN("Recovered retained message on topic {} was not stored: {}", item.topic,
                 result.warn);
      }
    }
  }
}

int GlobalSessionManager::enqueue_retained_snapshot(const MQTTString& client_id,
                                                    uint64_t durable_epoch,
                                                    const SubscriptionOptions& options,
                                                    bool subscription_existed,
                                                    RetainMatchResult matched)
{
  if (!retain_handling_delivers(options.retain_handling, subscription_existed))
    return 0;
  const std::string subscriber_id = from_mqtt_string(client_id);
  int delivered = 0;
  std::vector<DurableStore::Result> commits;
  try {
    for (size_t i = 0; i < matched.messages.size(); ++i) {
      const RetainedCopy& item = matched.messages[i];
      if (!item.content.is_valid())
        continue;
      const std::string sender_id = from_mqtt_string(item.content->sender_client_id);
      if (subscriber_id == sender_id && (implicit_no_local_ || options.no_local))
        continue;
      RetainedCopy current;
      if (!retain_store_ ||
          !retain_store_->peek(item.topic, current, std::chrono::steady_clock::now()) ||
          current.content.get() != item.content.get())
        continue;
      const uint8_t qos = std::min(options.qos, item.content->qos);
      Properties properties(item.content->properties, global_allocator_);
      properties.topic_alias = 0;
      properties.has_topic_alias = false;
      if (item.has_expiry) {
        const int64_t remain_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      item.expires_at - std::chrono::steady_clock::now())
                                      .count();
        if (remain_ms <= 0)
          continue;
        const uint32_t seconds = static_cast<uint32_t>((remain_ms + 999) / 1000);
        properties.has_message_expiry_interval = true;
        properties.message_expiry_interval = seconds == 0 ? 1 : seconds;
      }
      SharedMessageContentPtr outbound(new SharedMessageContent(
          item.content->topic_name, item.content->payload, qos, true, false, properties,
          item.content->sender_client_id, global_allocator_));
      if (item.has_expiry) {
        outbound->has_absolute_expiry = true;
        outbound->absolute_expiry = item.expires_at;
      }
      if (qos > 0 && durable_store_) {
        int64_t expires = 0;
        if (item.has_expiry) {
          const int64_t remain_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        item.expires_at - std::chrono::steady_clock::now())
                                        .count();
          if (remain_ms <= 0)
            continue;
          expires = DurableStore::now_ms() + remain_ms;
        }
        MQTTAllocator wire_allocator("retain_directed", MQTTMemoryTag::MEM_TAG_SESSION_MANAGER,
                                     4 * 1024 * 1024);
        MQTTParser serializer(&wire_allocator);
        serializer.set_protocol_version_hint(5);
        PublishPacket wire_packet(&wire_allocator);
        wire_packet.type = PacketType::PUBLISH;
        wire_packet.topic_name = item.content->topic_name;
        wire_packet.payload = item.content->payload;
        wire_packet.qos = 1;
        wire_packet.packet_id = 1;
        wire_packet.retain = true;
        wire_packet.dup = false;
        wire_packet.properties = Properties(properties, &wire_allocator);
        wire_packet.properties.topic_alias = 0;
        wire_packet.properties.has_topic_alias = false;
        MQTTBuffer wire(&wire_allocator);
        if (serializer.serialize_publish(&wire_packet, wire) != MQ_SUCCESS) {
          LOG_WARN("Failed to serialize retained publish for {}", subscriber_id);
          continue;
        }
        DurableStore::Result queued = durable_store_->enqueue_directed(
            subscriber_id, durable_epoch,
            std::string(reinterpret_cast<const char*>(wire.data()), wire.size()), expires, false);
        if (queued.deferred) {
          DurableStore::await(queued);
          if (queued.deferred)
            queued = durable_store_->enqueue_directed(
                subscriber_id, durable_epoch,
                std::string(reinterpret_cast<const char*>(wire.data()), wire.size()), expires,
                true);
        }
        if (!queued.ok) {
          LOG_WARN("Directed retained delivery failed for {}: {}", subscriber_id, queued.error);
          continue;
        }
        if (queued.stale)
          continue;
        if (queued.present) {
          if (queued.commit)
            commits.push_back(std::move(queued));
          ++delivered;
          continue;
        }
      }
      if (forward_publish_shared(client_id, outbound) == MQ_SUCCESS)
        ++delivered;
    }
  } catch (const std::bad_alloc&) {
    LOG_WARN("Insufficient memory while queueing retained messages for {}", subscriber_id);
    return MQ_ERR_MEMORY_ALLOC;
  }
  for (size_t i = 0; i < commits.size(); ++i) {
    DurableStore::await(commits[i]);
    if (!commits[i].ok)
      LOG_WARN("Directed retained delivery was not durable for {}: {}", subscriber_id,
               commits[i].error);
  }
  return delivered;
}

int GlobalSessionManager::deliver_retained(const MQTTString& client_id,
                                           const MQTTString& topic_filter,
                                           const SubscriptionOptions& options,
                                           bool subscription_existed, uint64_t durable_epoch)
{
  int ret = 0;
  if (!retain_available_ || !retain_store_ ||
      !retain_handling_delivers(options.retain_handling, subscription_existed)) {
    ret = 0;
  } else {
    RetainMatchResult matched;
    {
      RetainReplayGuard guard = lock_retain_replay();
      matched = match_retained(from_mqtt_string(topic_filter));
    }
    ret = enqueue_retained_snapshot(client_id, durable_epoch, options, subscription_existed,
                                    std::move(matched));
  }
  return ret;
}

void GlobalSessionManager::process_due_wills(auth::AuthManager* auth, bool flush_all)
{
  launch_due_wills(this, auth, std::this_thread::get_id(), flush_all);
}

void GlobalSessionManager::collect_protocol_counters(ProtocolCounterSnapshot& out) const
{
  out = ProtocolCounterSnapshot();
  std::vector<const ProtocolCounters*> blocks;
  {
    ReadLockGuard lock(managers_mutex_);
    blocks.reserve(thread_manager_array_.size());
    for (ThreadLocalSessionManager* manager : thread_manager_array_) {
      if (manager) {
        blocks.push_back(&manager->protocol_counters());
      }
    }
  }
  for (const ProtocolCounters* block : blocks) {
    out.add(*block);
  }
  uint64_t queued = 0;
  {
    ReadLockGuard lock(managers_mutex_);
    for (ThreadLocalSessionManager* manager : thread_manager_array_) {
      if (manager != NULL) {
        queued += manager->queued_total();
      }
    }
  }
  out.queued_messages = queued;
  const int64_t messages = retained_gauge_messages_.load(std::memory_order_relaxed);
  const int64_t bytes = retained_gauge_bytes_.load(std::memory_order_relaxed);
  out.retained_messages = messages > 0 ? static_cast<uint64_t>(messages) : 0;
  out.retained_bytes = bytes > 0 ? static_cast<uint64_t>(bytes) : 0;
}

ThreadLocalSessionManager* GlobalSessionManager::get_thread_manager()
{
  // 优先使用线程本地缓存，避免锁和哈希查找
  if (cached_manager_owner_ == this && cached_thread_manager_) {
    return cached_thread_manager_;
  }

  if (cached_manager_owner_ != this) {
    cached_thread_manager_ = nullptr;
    cached_manager_owner_ = this;
  }

  // 如果缓存为空，进行一次查找并缓存结果
  std::thread::id current_thread_id = std::this_thread::get_id();

  if (state_.load() == ManagerState::RUNNING) {
    // 运行时使用读锁，并发性能更好
    ReadLockGuard lock(managers_mutex_);
    auto it = thread_managers_.find(current_thread_id);
    if (it != thread_managers_.end()) {
      cached_thread_manager_ = it->second.get();
      cached_manager_owner_ = this;
      return cached_thread_manager_;
    }
  } else {
    // 注册阶段使用写锁，自动创建
    return register_thread_manager(current_thread_id);
  }

  LOG_WARN("Thread manager not found for thread: {}",
           std::hash<std::thread::id>{}(current_thread_id));
  return nullptr;
}

int GlobalSessionManager::register_session(const MQTTString& client_id,
                                           MQTTProtocolHandler* handler)
{
  int ret = MQ_SUCCESS;
  if (!handler) {
    LOG_ERROR("Cannot register session: handler is null");
    ret = MQ_ERR_PARAM_V2;
  } else {
    std::string client_id_str = from_mqtt_string(client_id);
    ThreadLocalSessionManager* thread_manager = get_thread_manager();
    if (!thread_manager) {
      LOG_ERROR("No thread manager available for session registration");
      ret = MQ_ERR_SESSION_THREAD_MISMATCH;
    } else {
      // 先占住 Client ID，再投递接管。等待期间不能持有任何 OS 锁。
      std::shared_ptr<SessionTakeoverGate> gate(new SessionTakeoverGate());
      ThreadLocalSessionManager* existing = NULL;
      const int timeout_ms = thread_manager->get_session_removal_timeout_ms();
      const std::chrono::steady_clock::time_point deadline =
          std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
      bool reservation_ready = false;
      while (ret == MQ_SUCCESS && !reservation_ready) {
        std::shared_ptr<SessionTakeoverGate> blocker;
        {
          WriteLockGuard lock(client_index_mutex_);
          std::unordered_map<std::string, std::shared_ptr<SessionTakeoverGate>>::iterator reserved =
              client_reservations_.find(client_id_str);
          // 占位要保留到索引安装完成。只等 done 会让下一个连接在发布前抢走 Client ID。
          if (reserved != client_reservations_.end() && reserved->second &&
              reserved->second != gate) {
            blocker = reserved->second;
          } else {
            client_reservations_[client_id_str] = gate;
            std::unordered_map<std::string, ClientRoute>::iterator found =
                client_to_manager_.find(client_id_str);
            existing = found == client_to_manager_.end() ? NULL : found->second.manager;
          }
        }
        if (!blocker) {
          reservation_ready = true;
        } else {
          const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
          if (now >= deadline) {
            // 没装上自己的占位，不能按自己的 gate 去释放别人的。
            LOG_WARN("Timed out waiting for in-flight session takeover of {}", client_id_str);
            ret = MQ_ERR_TIMEOUT_V2;
          } else {
            int slice_ms = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            if (slice_ms > 10) {
              slice_ms = 10;
            }
            if (slice_ms < 1) {
              slice_ms = 1;
            }
            runtime::current_runtime().wait(-1, 0, slice_ms);
          }
        }
      }

      if (ret == MQ_SUCCESS) {
        bool held = true;
        // 非泛型 lambda，只释放自己装上的占位。
        auto release_reservation = [&]() {
          if (held) {
            held = false;
            WriteLockGuard lock(client_index_mutex_);
            std::unordered_map<std::string, std::shared_ptr<SessionTakeoverGate>>::iterator
                reserved = client_reservations_.find(client_id_str);
            if (reserved != client_reservations_.end() && reserved->second == gate) {
              client_reservations_.erase(reserved);
            }
          }
        };

        if (existing) {
          const int posted = existing->enqueue_takeover(client_id_str, handler, gate);
          if (posted != MQ_SUCCESS) {
            release_reservation();
            ret = posted;
          } else {
            // 同一个 deadline 覆盖两段等待，CONNECT 总能在移除超时内拿到 CONNACK。
            while (ret == MQ_SUCCESS && !gate->done.load(std::memory_order_acquire)) {
              const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
              if (now >= deadline) {
                break;
              }
              int slice_ms = static_cast<int>(
                  std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
              if (slice_ms > 10) {
                slice_ms = 10;
              }
              if (slice_ms < 1) {
                slice_ms = 1;
              }
              runtime::current_runtime().wait(-1, 0, slice_ms);
            }
            if (!gate->done.load(std::memory_order_acquire)) {
              // 一旦 armed，旧线程自己收尾，只碰 gate，不再碰这里。
              const bool armed = !gate->cancel();
              if (!armed || !gate->done.load(std::memory_order_acquire)) {
                LOG_WARN("Timed out waiting for session takeover of {} ({})", client_id_str,
                         armed ? "old connection still cleaning up" : "request never picked up");
                release_reservation();
                ret = MQ_ERR_TIMEOUT_V2;
              }
            }
          }
        }

        if (ret == MQ_SUCCESS) {
          const int registered = thread_manager->register_handler(client_id, handler);
          if (registered != MQ_SUCCESS) {
            release_reservation();
            ret = registered;
          } else {
            // 占位还在自己手里时才发布索引，避免后写的连接覆盖先完成的主人。
            {
              WriteLockGuard lock(client_index_mutex_);
              std::unordered_map<std::string, std::shared_ptr<SessionTakeoverGate>>::iterator
                  reserved = client_reservations_.find(client_id_str);
              if (reserved != client_reservations_.end() && reserved->second == gate) {
                ClientRoute route;
                route.manager = thread_manager;
                route.budget.reset(new SessionQueueBudget());
                handler->set_queue_budget(route.budget);
                client_to_manager_[client_id_str] = route;
                client_reservations_.erase(reserved);
                held = false;
              }
            }
            if (held) {
              thread_manager->unregister_handler(client_id);
              release_reservation();
              ret = MQ_ERR_TIMEOUT_V2;
            } else {
              LOG_INFO("Session registered globally: {} thread {}", client_id_str,
                       std::hash<std::thread::id>{}(thread_manager->get_thread_id()));
            }
          }
        }
      }
    }
  }
  return ret;
}

int GlobalSessionManager::unregister_session(const MQTTString& client_id)
{
  int ret = 0;
  std::string client_id_str = from_mqtt_string(client_id);
  // 直接获取当前线程的管理器，避免全局查找开销
  ThreadLocalSessionManager* thread_manager = get_thread_manager();
  if (!thread_manager) {
    LOG_ERROR("No thread manager available for session unregistration");
    ret = MQ_ERR_SESSION_THREAD_MISMATCH;
  } else {
    // 从线程管理器中注销
    int result = thread_manager->unregister_handler(client_id);
    // 只有注销成功才从客户端索引中移除
    if (result == MQ_SUCCESS) {
      remove_client_index(client_id_str);
      LOG_INFO("Session unregistered globally: {}", client_id_str);
    }
    ret = result;
  }
  return ret;
}

ThreadLocalSessionManager* GlobalSessionManager::find_client_manager(const MQTTString& client_id)
{
  std::string client_id_str = from_mqtt_string(client_id);
  return fast_find_client_manager(client_id_str);
}

ThreadLocalSessionManager* GlobalSessionManager::fast_find_client_manager(
    const std::string& client_id_str) const
{
  // 使用读锁进行快速查找，支持高并发
  ReadLockGuard lock(client_index_mutex_);

  auto it = client_to_manager_.find(client_id_str);

  return (it != client_to_manager_.end()) ? it->second.manager : nullptr;
}

int GlobalSessionManager::find_client_route(const MQTTString& client_id, ClientRoute& route)
{
  int ret = MQ_SUCCESS;
  route = ClientRoute();
  ReadLockGuard lock(client_index_mutex_);
  std::unordered_map<std::string, ClientRoute>::const_iterator found =
      client_to_manager_.find(from_mqtt_string(client_id));
  if (found != client_to_manager_.end()) {
    route = found->second;
  }
  return ret;
}

int GlobalSessionManager::resolve_client_routes(const std::vector<MQTTString>& client_ids,
                                                std::vector<ClientRoute>& routes)
{
  int ret = MQ_SUCCESS;
  routes.clear();
  routes.resize(client_ids.size());
  ReadLockGuard lock(client_index_mutex_);
  for (size_t i = 0; i < client_ids.size(); ++i) {
    std::unordered_map<std::string, ClientRoute>::const_iterator found =
        client_to_manager_.find(from_mqtt_string(client_ids[i]));
    if (found != client_to_manager_.end()) {
      routes[i] = found->second;
    }
  }
  return ret;
}

void GlobalSessionManager::update_client_index(const std::string& client_id,
                                               ThreadLocalSessionManager* manager)
{
  WriteLockGuard lock(client_index_mutex_);
  ClientRoute& route = client_to_manager_[client_id];
  route.manager = manager;
}

void GlobalSessionManager::remove_client_index(const std::string& client_id)
{
  auto* local = get_thread_manager();
  WriteLockGuard lock(client_index_mutex_);
  auto found = client_to_manager_.find(client_id);
  if (found != client_to_manager_.end() && found->second.manager == local)
    client_to_manager_.erase(found);
}

int GlobalSessionManager::forward_publish(const MQTTString& target_client_id,
                                          const PublishPacket& packet,
                                          const MQTTString& sender_client_id)
{
  int ret = MQ_SUCCESS;
  ClientRoute route;
  find_client_route(target_client_id, route);
  if (route.manager == NULL) {
    LOG_WARN("Target client not found: {}", from_mqtt_string(target_client_id));
    ret = MQ_ERR_NOT_FOUND_V2;
  } else {
    PendingMessage message(packet, target_client_id, sender_client_id);
    message.budget = route.budget;
    if (MQ_FAIL(route.manager->enqueue_message(message))) {
      ret = MQ_ERR_QUEUE_FULL;
    } else {
      LOG_DEBUG("Message forwarded to client: {}", from_mqtt_string(target_client_id));
    }
  }
  return ret;
}

int GlobalSessionManager::forward_publish_shared(const MQTTString& target_client_id,
                                                 const SharedMessageContentPtr& content)
{
  int ret = MQ_SUCCESS;
  if (!content.is_valid()) {
    LOG_ERROR("Cannot forward invalid shared message content");
    ret = MQ_ERR_PARAM_V2;
  } else {
    ClientRoute route;
    find_client_route(target_client_id, route);
    if (route.manager == NULL) {
      LOG_WARN("Target client not found: {}", from_mqtt_string(target_client_id));
      ret = MQ_ERR_NOT_FOUND_V2;
    } else if (MQ_FAIL(route.manager->enqueue_shared_message(content, target_client_id,
                                                             route.budget))) {
      ret = MQ_ERR_QUEUE_FULL;
    } else {
      LOG_DEBUG("Shared message forwarded to client: {}", from_mqtt_string(target_client_id));
    }
  }
  return ret;
}

SharedMessageContentPtr GlobalSessionManager::get_or_create_shared_content(
    const PublishPacket& packet, const MQTTString& sender_client_id)
{
  if (!message_cache_) {
    LOG_ERROR("Message cache not initialized");
    return SharedMessageContentPtr();
  }

  return message_cache_->get_or_create_content_from_packet(packet, sender_client_id);
}

int GlobalSessionManager::batch_forward_publish(const std::vector<MQTTString>& target_client_ids,
                                                const SharedMessageContentPtr& content)
{
  int ret = 0;
  if (!content.is_valid()) {
    LOG_ERROR("Cannot forward invalid shared message content");
    ret = MQ_ERR_PARAM_V2;
  } else if (target_client_ids.empty()) {
    ret = 0;
  } else {
    struct RoutedGroup
    {
      std::vector<MQTTString> ids;
      std::vector<std::shared_ptr<SessionQueueBudget>> budgets;
    };
    std::unordered_map<ThreadLocalSessionManager*, RoutedGroup> manager_groups;
    std::vector<MQTTString> lookup_ids = target_client_ids;
    std::vector<ClientRoute> routes;
    resolve_client_routes(lookup_ids, routes);
    for (size_t i = 0; i < target_client_ids.size(); ++i) {
      if (routes[i].manager != NULL) {
        RoutedGroup& group = manager_groups[routes[i].manager];
        group.ids.push_back(target_client_ids[i]);
        group.budgets.push_back(routes[i].budget);
      } else {
        LOG_WARN("Target client not found: {}", from_mqtt_string(target_client_ids[i]));
      }
    }
    int forwarded_count = 0;
    for (std::unordered_map<ThreadLocalSessionManager*, RoutedGroup>::iterator group =
             manager_groups.begin();
         group != manager_groups.end(); ++group) {
      uint32_t rejected = 0;
      const int accepted = group->first->enqueue_shared_messages(content, group->second.ids,
                                                                 group->second.budgets, rejected);
      if (accepted > 0) {
        forwarded_count += accepted;
      }
    }
    LOG_DEBUG("Batch forwarded shared message to {} clients across {} threads", forwarded_count,
              manager_groups.size());
    ret = forwarded_count;
  }
  return ret;
}

// subscribers 来自 find_subscribers，已按 client_id 字节序排好，同一客户端连续出现。
// No Local 在合并前按单条订阅判断。QoS 不高于已选订阅时保留先出现的那条。
std::vector<GlobalSessionManager::PlannedDelivery>
GlobalSessionManager::plan_subscription_deliveries(const std::vector<SubscriberInfo>& subscribers,
                                                   const std::string& sender_id,
                                                   uint8_t message_qos, bool message_retain,
                                                   bool implicit_no_local)
{
  std::vector<PlannedDelivery> planned;
  for (const SubscriberInfo& subscriber : subscribers) {
    if (mqtt_string_equals(subscriber.client_id, sender_id) &&
        (implicit_no_local || subscriber.no_local)) {
      continue;
    }
    const uint8_t delivery_qos = std::min(subscriber.qos, message_qos);
    const bool retain = subscriber.retain_as_published && message_retain;
    if (!planned.empty() && planned.back().client_id == subscriber.client_id) {
      PlannedDelivery& chosen = planned.back();
      if (subscriber.qos > chosen.subscription_qos) {
        chosen.qos = delivery_qos;
        chosen.retain = retain;
        chosen.subscription_qos = subscriber.qos;
      }
    } else {
      planned.push_back(
          PlannedDelivery{subscriber.client_id, delivery_qos, retain, subscriber.qos});
    }
  }
  return planned;
}

int GlobalSessionManager::publish_retained_and_durable(
    const MQTTString& topic, const PublishPacket& packet, const MQTTString& sender_client_id,
    const std::string& sender_id, bool expired_now, std::vector<std::string>& persisted_targets,
    size_t& persisted_count, std::vector<PlannedDelivery>& planned, int& lookup,
    bool& planned_ready, FanoutResult& fanout)
{
  int ret = MQ_SUCCESS;
  if (packet.retain && retain_store_) {
    const std::string topic_str = from_mqtt_string(topic);
    const bool deleting =
        packet.payload.empty() || (packet.properties.has_message_expiry_interval &&
                                   packet.properties.message_expiry_interval == 0);
    const bool may_publish = durable_store_ && packet.qos == 1 && !expired_now;
    std::string wire;
    bool wire_ready = false;
    int64_t publish_expires = 0;
    bool memory_done = false;
    bool publish_done = false;
    bool put_done = false;
    bool lookup_done = false;
    bool had_previous = false;
    RetainedCopy previous;
    const SharedMessageContent* installed = nullptr;
    DurableStore::Result publish_result;
    DurableStore::Result put_result;
    auto fill_lookup = [&]() {
      if (!lookup_done) {
        plan_live_targets(topic, sender_id, packet.qos, packet.retain, planned, lookup);
        lookup_done = true;
      }
    };
    for (;;) {
      const bool want_publish = may_publish && durable_store_->has_subscriptions();
      if (want_publish && !wire_ready && !publish_done && !memory_done) {
        try {
          MQTTAllocator wire_allocator("durable_publish", MQTTMemoryTag::MEM_TAG_SESSION_MANAGER,
                                       4 * 1024 * 1024);
          MQTTParser serializer(&wire_allocator);
          serializer.set_protocol_version_hint(5);
          PublishPacket copy(&wire_allocator);
          copy.type = PacketType::PUBLISH;
          copy.topic_name = packet.topic_name;
          copy.payload = packet.payload;
          copy.qos = 1;
          copy.packet_id = 1;
          // One stored wire is shared by every durable recipient, so it cannot
          // carry a different retain flag per subscription. Restored Retain As
          // Published still applies on the live path. This copy keeps retain clear.
          copy.retain = false;
          copy.dup = false;
          copy.properties = Properties(packet.properties, &wire_allocator);
          copy.properties.topic_alias = 0;
          MQTTBuffer encoded(&wire_allocator);
          if (serializer.serialize_publish(&copy, encoded) != MQ_SUCCESS) {
            ret = MQ_ERR_INTERNAL;
            break;
          }
          wire.assign(reinterpret_cast<const char*>(encoded.data()), encoded.size());
          publish_expires = packet.properties.message_expiry_interval
                                ? DurableStore::now_ms() +
                                      int64_t(packet.properties.message_expiry_interval) * 1000
                                : 0;
          wire_ready = true;
        } catch (const std::exception& error) {
          LOG_WARN("Persistent publish failed: {}", error.what());
          ret = MQ_ERR_INTERNAL;
          break;
        }
      }
      RetainReplayGuard guard = lock_retain_replay();
      const bool want_publish_now =
          may_publish && !memory_done && !publish_done && durable_store_->has_subscriptions();
      if (want_publish_now) {
        if (!wire_ready) {
          guard.unlock();
          continue;
        }
        fill_lookup();
        publish_result = durable_store_->publish(topic_str, wire, sender_id, publish_expires,
                                                 implicit_no_local_, false, true);
        if (publish_result.deferred) {
          lookup_done = false;
          planned.clear();
          guard.unlock();
          runtime::current_runtime().wait(-1, 0, 1);
          continue;
        }
        if (!publish_result.ok) {
          LOG_WARN("Persistent publish refused: {}", publish_result.error);
          ret = publish_result.quota_exceeded ? MQ_ERR_PUBLISH_QUOTA : MQ_ERR_INTERNAL;
          break;
        }
        publish_done = true;
        persisted_count = publish_result.accepted_targets;
        persisted_targets = publish_result.targets;
        if (persisted_count > 0) {
          fanout.durable_accepted = true;
        }
      }
      if (!memory_done) {
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        had_previous = retain_store_->peek(topic_str, previous, now);
        const RetainWriteResult stored =
            retain_store_->store(packet, sender_client_id, retain_config_, now);
        note_retained_delta(stored.message_delta, stored.byte_delta);
        if (stored.kind == RetainWriteResult::Rejected) {
          note_retained_not_stored();
          if (stored.warn)
            LOG_WARN("Retained message on topic {} was not stored: {}", topic_str, stored.warn);
          fill_lookup();
          break;
        }
        if (!deleting) {
          RetainedCopy current;
          if (retain_store_->peek(topic_str, current, now)) {
            installed = current.content.get();
          }
          fanout.durable_accepted = true;
        }
        memory_done = true;
        fill_lookup();
      }
      if (durable_store_ && !put_done) {
        int64_t retain_expires = 0;
        if (!deleting && packet.properties.has_message_expiry_interval) {
          retain_expires = DurableStore::now_ms() +
                           static_cast<int64_t>(packet.properties.message_expiry_interval) * 1000;
        }
        if (deleting) {
          put_result = durable_store_->clear_retained(topic_str, false, true);
        } else {
          DurableStore::RetainedProperties retained_properties;
          retained_properties.payload_format_indicator = packet.properties.payload_format_indicator;
          retained_properties.content_type = from_mqtt_string(packet.properties.content_type);
          retained_properties.response_topic = from_mqtt_string(packet.properties.response_topic);
          retained_properties.correlation_data.assign(packet.properties.correlation_data.begin(),
                                                      packet.properties.correlation_data.end());
          retained_properties.user_properties.reserve(packet.properties.user_properties.size());
          for (size_t i = 0; i < packet.properties.user_properties.size(); ++i) {
            retained_properties.user_properties.emplace_back(
                from_mqtt_string(packet.properties.user_properties[i].first),
                from_mqtt_string(packet.properties.user_properties[i].second));
          }
          const std::string payload(packet.payload.begin(), packet.payload.end());
          put_result =
              durable_store_->put_retained(topic_str, packet.qos, payload, sender_id,
                                           retain_expires, false, retained_properties, true);
        }
        if (put_result.deferred) {
          guard.unlock();
          runtime::current_runtime().wait(-1, 0, 1);
          continue;
        }
        if (!put_result.ok) {
          rollback_retained(topic_str, had_previous, previous, installed);
          LOG_WARN("Retained message on topic {} was not durable: {}", topic_str, put_result.error);
          note_retained_not_stored();
          ret = put_result.quota_exceeded ? MQ_ERR_PUBLISH_QUOTA : MQ_ERR_INTERNAL;
          break;
        }
        put_done = true;
      }
      break;
    }
    if (MQ_SUCC(ret)) {
      if (put_done) {
        DurableStore::await(put_result);
      }
      if (publish_done) {
        DurableStore::await(publish_result);
      }
      if (put_done && !put_result.ok) {
        rollback_retained(topic_str, had_previous, previous, installed);
        LOG_WARN("Retained message on topic {} was not durable: {}", topic_str, put_result.error);
        note_retained_not_stored();
        ret = put_result.quota_exceeded ? MQ_ERR_PUBLISH_QUOTA : MQ_ERR_INTERNAL;
      } else if (publish_done && !publish_result.ok) {
        LOG_WARN("Persistent publish refused: {}", publish_result.error);
        ret = publish_result.quota_exceeded ? MQ_ERR_PUBLISH_QUOTA : MQ_ERR_INTERNAL;
      } else {
        planned_ready = true;
      }
    }
  }

  if (MQ_SUCC(ret) && !planned_ready) {
    plan_live_targets(topic, sender_id, packet.qos, packet.retain, planned, lookup);
    if (durable_store_ && !expired_now && packet.qos == 1 && durable_store_->has_subscriptions()) {
      try {
        MQTTAllocator wire_allocator("durable_publish", MQTTMemoryTag::MEM_TAG_SESSION_MANAGER,
                                     4 * 1024 * 1024);
        MQTTParser serializer(&wire_allocator);
        serializer.set_protocol_version_hint(5);
        PublishPacket copy(&wire_allocator);
        copy.type = PacketType::PUBLISH;
        copy.topic_name = packet.topic_name;
        copy.payload = packet.payload;
        copy.qos = 1;
        copy.packet_id = 1;
        copy.retain = false;
        copy.dup = false;
        copy.properties = Properties(packet.properties, &wire_allocator);
        copy.properties.topic_alias = 0;
        MQTTBuffer encoded(&wire_allocator);
        if (serializer.serialize_publish(&copy, encoded) != MQ_SUCCESS) {
          ret = MQ_ERR_INTERNAL;
        } else {
          int64_t expires = packet.properties.message_expiry_interval
                                ? DurableStore::now_ms() +
                                      int64_t(packet.properties.message_expiry_interval) * 1000
                                : 0;
          auto result = durable_store_->publish(
              from_mqtt_string(topic),
              std::string(reinterpret_cast<const char*>(encoded.data()), encoded.size()),
              from_mqtt_string(sender_client_id), expires, implicit_no_local_);
          if (!result.ok) {
            LOG_WARN("Persistent publish refused: {}", result.error);
            ret = result.quota_exceeded ? MQ_ERR_PUBLISH_QUOTA : MQ_ERR_INTERNAL;
          } else {
            persisted_count = result.accepted_targets;
            persisted_targets = std::move(result.targets);
            if (persisted_count > 0) {
              fanout.durable_accepted = true;
            }
          }
        }
      } catch (const std::exception& error) {
        LOG_WARN("Persistent publish failed: {}", error.what());
        ret = MQ_ERR_INTERNAL;
      }
    }
  }
  return ret;
}

int GlobalSessionManager::plan_live_targets(const MQTTString& topic, const std::string& sender_id,
                                            uint8_t message_qos, bool message_retain,
                                            std::vector<PlannedDelivery>& planned, int& lookup)
{
  int ret = MQ_SUCCESS;
  thread_local std::vector<SubscriberInfo> subscribers;
  lookup = find_topic_subscribers(topic, subscribers);
  if (lookup == MQ_SUCCESS) {
    planned = plan_subscription_deliveries(subscribers, sender_id, message_qos, message_retain,
                                           implicit_no_local_);
  }
  return ret;
}

void GlobalSessionManager::await_target_drain(const ClientRoute& route, int64_t deadline_ms)
{
  // 只在发布者读协程里调用，不持有 client_index / sessions / RetainReplayGuard。
  int64_t now_ms = steady_ms_now();
  while (route.budget && route.budget->queued.load(std::memory_order_relaxed) > session_low_ &&
         !budget_is_stalled(*route.budget, now_ms, session_low_) && now_ms < deadline_ms) {
    (void)runtime::current_runtime().wait(-1, 0, 1);
    now_ms = steady_ms_now();
  }
}

int GlobalSessionManager::fanout_live_targets(const MQTTString& topic, const PublishPacket& packet,
                                              const MQTTString& sender_client_id,
                                              const std::vector<std::string>& persisted_targets,
                                              size_t persisted_count,
                                              const std::vector<PlannedDelivery>& planned,
                                              int& forwarded_count, FanoutResult& fanout,
                                              int backpressure_wait_ms)
{
  int ret = MQ_SUCCESS;
  forwarded_count = int(persisted_count);
  try {
    bool delivered_direct = false;
    // 单目标 QoS0 且队列空时直接写套接字，避免每条发布都复制一份共享内容。
    if (packet.qos == 0 && persisted_count == 0 && planned.size() == 1 && planned[0].qos == 0) {
      ClientRoute route;
      (void)find_client_route(planned[0].client_id, route);
      if (route.manager != NULL && route.manager->get_thread_id() == std::this_thread::get_id()) {
        const int64_t now_ms = steady_ms_now();
        const bool idle =
            !route.budget || route.budget->queued.load(std::memory_order_relaxed) == 0;
        const bool stalled = route.budget && budget_is_stalled(*route.budget, now_ms, session_low_);
        if (idle && !stalled) {
          SafeHandlerRef handler = route.manager->get_safe_handler(planned[0].client_id);
          if (handler.is_valid() && handler.get()->supports_direct_qos0()) {
            const int sent = handler.get()->try_send_publish_qos0(
                packet.topic_name, packet.payload, planned[0].retain, packet.properties);
            if (sent == MQ_SUCCESS || sent == MQ_ERR_PACKET_DROPPED) {
              ++fanout.matched;
              ++forwarded_count;
              ++fanout.accepted;
              delivered_direct = true;
            } else if (sent != MQ_ERR_SOCKET_TIMEOUT && sent != MQ_ERR_AUTH_PENDING) {
              ++fanout.matched;
              ++fanout.unavailable;
              delivered_direct = true;
            }
          }
        }
      }
    }
    // Previously every recipient copied the payload using the publisher's
    // 1-MiB allocator. A single 4-KiB publish to 500 recipients could exhaust
    // it and throw out of the MQTT coroutine. One owned snapshot per publish
    // also survives the publishing connection being closed while delivery waits.
    if (!delivered_direct) {
      SharedMessageContentPtr content(new SharedMessageContent(
          packet.topic_name, packet.payload, packet.qos, packet.retain, packet.dup,
          packet.properties, sender_client_id, global_allocator_));
      std::unordered_map<uint8_t, SharedMessageContentPtr> shaped;
      std::vector<MQTTString> live_ids;
      std::vector<SharedMessageContentPtr> live_outbound;
      live_ids.reserve(planned.size());
      live_outbound.reserve(planned.size());
      for (const PlannedDelivery& delivery : planned) {
        if (persisted_target_contains(persisted_targets, delivery.client_id)) {
          continue;
        }
        ++fanout.matched;
        SharedMessageContentPtr outbound = content;
        if (delivery.qos != packet.qos || delivery.retain != packet.retain) {
          const uint8_t key = static_cast<uint8_t>((delivery.qos << 1) | (delivery.retain ? 1 : 0));
          std::unordered_map<uint8_t, SharedMessageContentPtr>::iterator found = shaped.find(key);
          if (found == shaped.end()) {
            // 降级或改写后的投递是一条新报文，不能沿用入站重传的 DUP。
            outbound = SharedMessageContentPtr(new SharedMessageContent(
                packet.topic_name, packet.payload, delivery.qos, delivery.retain, false,
                packet.properties, sender_client_id, global_allocator_));
            shaped.emplace(key, outbound);
          } else {
            outbound = found->second;
          }
        }
        live_ids.push_back(delivery.client_id);
        live_outbound.push_back(outbound);
      }
      std::vector<ClientRoute> routes;
      resolve_client_routes(live_ids, routes);
      const int effective_wait = packet.retain ? 0 : backpressure_wait_ms;
      const int64_t begin_ms = steady_ms_now();
      const int64_t deadline_ms =
          effective_wait > 0 ? begin_ms + static_cast<int64_t>(effective_wait) : begin_ms;
      bool counted_wait = false;
      int64_t waited_ms = 0;
      const std::string sender = from_mqtt_string(sender_client_id);
      for (size_t i = 0; i < live_ids.size(); ++i) {
        const ClientRoute& route = routes[i];
        if (route.manager == NULL) {
          ++fanout.unavailable;
        } else {
          const int64_t now_ms = steady_ms_now();
          const bool self_target = from_mqtt_string(live_ids[i]) == sender;
          const bool high =
              route.budget && route.budget->queued.load(std::memory_order_relaxed) >= session_high_;
          const bool stalled =
              route.budget && budget_is_stalled(*route.budget, now_ms, session_low_);
          if (effective_wait > 0 && high && !self_target && !stalled && now_ms < deadline_ms) {
            const int64_t before_ms = steady_ms_now();
            await_target_drain(route, deadline_ms);
            const int64_t after_ms = steady_ms_now();
            counted_wait = true;
            if (after_ms > before_ms) {
              waited_ms += after_ms - before_ms;
            }
          }
          int one = MQ_SUCCESS;
          const SharedMessageContentPtr& outbound = live_outbound[i];
          one = route.manager->enqueue_shared_message(outbound, live_ids[i], route.budget);
          if (one == MQ_SUCCESS) {
            ++forwarded_count;
            ++fanout.accepted;
          } else if (one == MQ_ERR_QUEUE_FULL) {
            ++fanout.rejected_quota;
          } else if (one == MQ_ERR_NOT_FOUND_V2) {
            ++fanout.unavailable;
          }
        }
      }
      if (counted_wait) {
        note_publish_backpressure(1, waited_ms > 0 ? static_cast<uint64_t>(waited_ms) : 0);
      }
    }
  } catch (const std::bad_alloc&) {
    LOG_WARN("Insufficient memory while queuing PUBLISH fanout");
    ret = MQ_ERR_MEMORY_ALLOC;
  }
  if (MQ_SUCC(ret)) {
    LOG_DEBUG("Forwarded PUBLISH message to {} subscribers for topic: {}", forwarded_count,
              from_mqtt_string(topic));
  }
  return ret;
}

int GlobalSessionManager::forward_publish_by_topic(const MQTTString& topic,
                                                   const PublishPacket& packet,
                                                   const MQTTString& sender_client_id)
{
  FanoutResult fanout;
  return forward_publish_by_topic(topic, packet, sender_client_id, fanout);
}

int GlobalSessionManager::forward_publish_by_topic(const MQTTString& topic,
                                                   const PublishPacket& packet,
                                                   const MQTTString& sender_client_id,
                                                   FanoutResult& fanout, int backpressure_wait_ms)
{
  // 入站别名必须在调用前解析，主题已替换，topic_alias 已清零。
  // 这里继续拒绝未解析的别名，避免空主题或别名进入日志和转发。
  int ret = MQ_SUCCESS;
  fanout = FanoutResult();
  if (topic.empty() || topic.find('+') != MQTTString::npos || topic.find('#') != MQTTString::npos ||
      topic.find('\0') != MQTTString::npos || packet.properties.topic_alias != 0) {
    ret = MQ_ERR_PUBLISH_TOPIC;
  } else if (durable_store_ && packet.qos > 1) {
    // This mode advertises maximum QoS 1.
    ret = MQ_ERR_PACKET_INVALID;
  } else {
    const bool expired_now = packet.properties.has_message_expiry_interval &&
                             packet.properties.message_expiry_interval == 0;
    std::vector<std::string> persisted_targets;
    size_t persisted_count = 0;
    const std::string sender_id = from_mqtt_string(sender_client_id);
    std::vector<PlannedDelivery> planned;
    int lookup = MQ_SUCCESS;
    bool planned_ready = false;
    int forwarded_count = 0;
    if (MQ_FAIL(publish_retained_and_durable(topic, packet, sender_client_id, sender_id,
                                             expired_now, persisted_targets, persisted_count,
                                             planned, lookup, planned_ready, fanout))) {
    } else if (expired_now) {
      ret = 0;
    } else if (MQ_FAIL(lookup)) {
      LOG_ERROR("Failed to find subscribers for topic: {}", from_mqtt_string(topic));
      ret = 0;
    } else if (planned.empty()) {
      ret = int(persisted_count);
    } else if (MQ_FAIL(fanout_live_targets(topic, packet, sender_client_id, persisted_targets,
                                           persisted_count, planned, forwarded_count, fanout,
                                           backpressure_wait_ms))) {
    } else {
      ret = forwarded_count;
    }
  }
  return ret;
}

int GlobalSessionManager::forward_publish_by_topic_shared(const MQTTString& topic,
                                                          const SharedMessageContentPtr& content)
{
  if (!content.is_valid()) {
    LOG_ERROR("Cannot forward invalid shared message content");
    return MQ_ERR_PARAM_V2;
  }

  // 使用高性能主题匹配树查找订阅者
  std::vector<SubscriberInfo> subscribers;
  int ret = find_topic_subscribers(topic, subscribers);
  if (MQ_FAIL(ret)) {
    LOG_ERROR("Failed to find subscribers for topic: {}", from_mqtt_string(topic));
    return 0;
  }

  const std::string sender_id = from_mqtt_string(content->sender_client_id);
  const std::vector<PlannedDelivery> planned = plan_subscription_deliveries(
      subscribers, sender_id, content->qos, content->retain, implicit_no_local_);
  if (planned.empty()) {
    LOG_DEBUG("No subscribers found for topic: {}", from_mqtt_string(topic));
    return 0;
  }

  int forwarded_count = 0;
  try {
    std::unordered_map<uint8_t, SharedMessageContentPtr> shaped;
    std::unordered_map<uint8_t, std::vector<MQTTString>> groups;
    for (const PlannedDelivery& delivery : planned) {
      const uint8_t key = static_cast<uint8_t>((delivery.qos << 1) | (delivery.retain ? 1 : 0));
      groups[key].push_back(delivery.client_id);
      if (shaped.find(key) == shaped.end()) {
        if (delivery.qos == content->qos && delivery.retain == content->retain) {
          shaped.emplace(key, content);
        } else {
          shaped.emplace(
              key, SharedMessageContentPtr(new SharedMessageContent(
                       content->topic_name, content->payload, delivery.qos, delivery.retain, false,
                       content->properties, content->sender_client_id, global_allocator_)));
        }
      }
    }
    for (const auto& group : groups) {
      forwarded_count += batch_forward_publish(group.second, shaped[group.first]);
    }
  } catch (const std::bad_alloc&) {
    LOG_WARN("Insufficient memory while queuing shared PUBLISH fanout");
    return MQ_ERR_MEMORY_ALLOC;
  }

  LOG_DEBUG("Forwarded shared PUBLISH message to {} subscribers for topic: {}", forwarded_count,
            from_mqtt_string(topic));

  return forwarded_count;
}

size_t GlobalSessionManager::get_total_session_count() const
{
  ReadLockGuard lock(managers_mutex_);

  size_t total_count = 0;
  for (const ThreadLocalSessionManager* manager : thread_manager_array_) {
    total_count += manager->get_handler_count();
  }

  return total_count;
}

std::vector<MQTTString> GlobalSessionManager::get_all_client_ids() const
{
  ReadLockGuard lock(managers_mutex_);

  std::vector<MQTTString> all_client_ids;

  for (const ThreadLocalSessionManager* manager : thread_manager_array_) {
    std::vector<MQTTString> thread_clients = manager->get_all_client_ids();
    all_client_ids.insert(all_client_ids.end(), thread_clients.begin(), thread_clients.end());
  }

  return all_client_ids;
}

bool GlobalSessionManager::is_topic_match(const MQTTString& topic,
                                          const MQTTString& topic_filter) const
{
  return match_topic_filter(topic, topic_filter);
}

std::vector<MQTTString> GlobalSessionManager::get_subscribers(const MQTTString& topic) const
{
  std::vector<MQTTString> subscribers;
  ReadLockGuard lock(managers_mutex_);

  for (ThreadLocalSessionManager* manager : thread_manager_array_) {
    std::vector<MQTTString> thread_clients = manager->get_all_client_ids();

    for (const MQTTString& client_id : thread_clients) {
      SafeHandlerRef safe_handler = manager->get_safe_handler(client_id);
      if (safe_handler.is_valid()) {
        MQTTProtocolHandler* handler = safe_handler.get();
        if (handler) {
          MQTTVector<MQTTString> subscriptions;
          int result = handler->get_subscriptions(subscriptions);
          if (result == MQ_SUCCESS) {
            for (const MQTTString& subscription : subscriptions) {
              if (is_topic_match(topic, subscription)) {
                subscribers.push_back(client_id);
                break;
              }
            }
          } else {
            LOG_WARN("Failed to get subscriptions for client {}: {}", from_mqtt_string(client_id),
                     result);
          }
        }
      }
    }
  }

  return subscribers;
}

int GlobalSessionManager::cleanup_all_invalid_sessions()
{
  // 使用读锁收集需要清理的管理器
  std::vector<ThreadLocalSessionManager*> managers_to_clean;
  {
    ReadLockGuard lock(managers_mutex_);
    managers_to_clean.assign(thread_manager_array_.begin(), thread_manager_array_.end());
  }

  int total_cleaned = 0;
  for (ThreadLocalSessionManager* manager : managers_to_clean) {
    total_cleaned += manager->cleanup_invalid_handlers();
  }

  // 清理客户端索引中的无效条目
  {
    WriteLockGuard client_lock(client_index_mutex_);

    auto it = client_to_manager_.begin();
    while (it != client_to_manager_.end()) {
      // 检查对应的handler是否有效
      ThreadLocalSessionManager* manager = it->second.manager;
      SafeHandlerRef safe_handler =
          manager == NULL ? SafeHandlerRef()
                          : manager->get_safe_handler(to_mqtt_string(it->first, nullptr));
      if (!safe_handler.is_valid()) {
        it = client_to_manager_.erase(it);
      } else {
        ++it;
      }
    }
  }

  if (total_cleaned > 0) {
    LOG_INFO("Cleaned up {} invalid sessions globally", total_cleaned);
  }

  return total_cleaned;
}

bool GlobalSessionManager::match_topic_filter(const MQTTString& topic,
                                              const MQTTString& filter) const
{
  // 复用原有实现的主题匹配逻辑
  if (topic.empty() && filter.empty()) {
    return true;
  }

  if (filter.empty()) {
    return false;
  }

  // A root '+' or '#' does not match a topic whose first character is '$'.
  if (!topic.empty() && topic[0] == '$' && (filter[0] == '#' || filter[0] == '+')) {
    return false;
  }

  // 如果过滤器是 '#'，匹配所有非 '$' 主题
  if (filter == MQTTString(1, '#')) {
    return true;
  }

  // 将主题和过滤器分割成级别
  std::vector<MQTTString> topic_levels;
  std::vector<MQTTString> filter_levels;

  // 分割主题
  size_t start = 0;
  size_t pos = 0;
  while ((pos = topic.find('/', start)) != MQTTString::npos) {
    topic_levels.push_back(topic.substr(start, pos - start));
    start = pos + 1;
  }
  if (start < topic.size()) {
    topic_levels.push_back(topic.substr(start));
  }

  // 分割过滤器
  start = 0;
  pos = 0;
  while ((pos = filter.find('/', start)) != MQTTString::npos) {
    filter_levels.push_back(filter.substr(start, pos - start));
    start = pos + 1;
  }
  if (start < filter.size()) {
    filter_levels.push_back(filter.substr(start));
  }

  // 执行匹配
  size_t topic_idx = 0;
  size_t filter_idx = 0;

  while (filter_idx < filter_levels.size() && topic_idx < topic_levels.size()) {
    const MQTTString& filter_level = filter_levels[filter_idx];
    const MQTTString& topic_level = topic_levels[topic_idx];

    if (filter_level == MQTTString(1, '#')) {
      // 多级通配符，匹配剩余所有级别
      return true;
    } else if (filter_level == MQTTString(1, '+')) {
      // 单级通配符，匹配当前级别
      topic_idx++;
      filter_idx++;
    } else if (filter_level == topic_level) {
      // 精确匹配
      topic_idx++;
      filter_idx++;
    } else {
      // 不匹配
      return false;
    }
  }

  // 检查是否都匹配完了
  if (filter_idx < filter_levels.size()) {
    // 过滤器还有剩余，只有当最后一个是'#'时才匹配
    return filter_levels[filter_idx] == MQTTString(1, '#');
  }

  return topic_idx == topic_levels.size();
}

int GlobalSessionManager::cleanup_message_cache(int max_age_seconds)
{
  int ret = 0;
  if (!message_cache_) {
    LOG_ERROR("Message cache not initialized");
    ret = MQ_ERR_INTERNAL;
  } else {
    message_cache_->cleanup_expired_content(max_age_seconds);
    LOG_DEBUG("Message cache cleanup completed, max age: {} seconds", max_age_seconds);
    ret = MQ_SUCCESS;
  }
  return ret;
}

int GlobalSessionManager::get_message_cache_size(size_t& cache_size) const
{
  int ret = 0;
  cache_size = 0;
  if (!message_cache_) {
    LOG_ERROR("Message cache not initialized");
    ret = MQ_ERR_INTERNAL;
  } else {
    cache_size = message_cache_->get_cache_size();
    ret = MQ_SUCCESS;
  }
  return ret;
}

// ============================================================================
// 新的主题匹配树相关方法实现
// ============================================================================

int GlobalSessionManager::subscribe_topic(const MQTTString& topic_filter,
                                          const MQTTString& client_id, uint8_t qos)
{
  SubscriptionOptions options;
  options.qos = qos;
  return subscribe_topic(topic_filter, client_id, options);
}

int GlobalSessionManager::subscribe_topic(const MQTTString& topic_filter,
                                          const MQTTString& client_id,
                                          const SubscriptionOptions& options)
{
  int ret = 0;
  if (!topic_tree_) {
    LOG_ERROR("Topic tree not initialized");
    ret = MQ_ERR_INTERNAL;
  } else {
    int result = topic_tree_->subscribe(topic_filter, client_id, options);
    if (result == MQ_SUCCESS) {
      LOG_DEBUG("Client {} subscribed to topic filter {} with QoS {}", from_mqtt_string(client_id),
                from_mqtt_string(topic_filter), options.qos);
    } else {
      LOG_ERROR("Failed to subscribe client {} to topic filter {}: error {}",
                from_mqtt_string(client_id), from_mqtt_string(topic_filter), result);
    }
    ret = result;
  }
  return ret;
}

int GlobalSessionManager::unsubscribe_topic(const MQTTString& topic_filter,
                                            const MQTTString& client_id)
{
  int ret = 0;
  if (!topic_tree_) {
    LOG_ERROR("Topic tree not initialized");
    ret = MQ_ERR_INTERNAL;
  } else {
    int result = topic_tree_->unsubscribe(topic_filter, client_id);
    if (result == MQ_SUCCESS) {
      LOG_DEBUG("Client {} unsubscribed from topic filter {}", from_mqtt_string(client_id),
                from_mqtt_string(topic_filter));
    } else {
      LOG_WARN("Failed to unsubscribe client {} from topic filter {}: error {}",
               from_mqtt_string(client_id), from_mqtt_string(topic_filter), result);
    }
    ret = result;
  }
  return ret;
}

int GlobalSessionManager::unsubscribe_all_topics(const MQTTString& client_id)
{
  int ret = 0;
  if (!topic_tree_) {
    LOG_ERROR("Topic tree not initialized");
    ret = 0;
  } else {
    int unsubscribed_count = topic_tree_->unsubscribe_all(client_id);
    if (unsubscribed_count == 0) {
      LOG_DEBUG("Unsubscribed client {} from {} topics", from_mqtt_string(client_id),
                unsubscribed_count);
    } else {
      LOG_INFO("Unsubscribed client {} from {} topics", from_mqtt_string(client_id),
               unsubscribed_count);
    }
    ret = unsubscribed_count;
  }
  return ret;
}

int GlobalSessionManager::get_client_subscriptions(const MQTTString& client_id,
                                                   std::vector<MQTTString>& subscriptions) const
{
  subscriptions.clear();

  if (!topic_tree_) {
    LOG_ERROR("Topic tree not initialized");
    return MQ_ERR_INTERNAL;
  }

  TopicTreeLevelVector owned_subscriptions{TopicTreeAllocator<MQTTString>(global_allocator_)};
  int ret = topic_tree_->get_client_subscriptions(client_id, owned_subscriptions);
  if (MQ_FAIL(ret)) {
    LOG_ERROR("Failed to get client subscriptions: {}", ret);
    return ret;
  }

  subscriptions.reserve(owned_subscriptions.size());
  for (const auto& subscription : owned_subscriptions) {
    subscriptions.push_back(subscription);
  }

  return MQ_SUCCESS;
}

int GlobalSessionManager::find_topic_subscribers(const MQTTString& topic,
                                                 std::vector<SubscriberInfo>& subscribers) const
{
  int ret = MQ_SUCCESS;
  subscribers.clear();

  if (!topic_tree_) {
    LOG_ERROR("Topic tree not initialized");
    ret = MQ_ERR_INTERNAL;
  } else {
    struct CachedSubscriber
    {
      std::string client_id;
      uint8_t qos;
      bool no_local;
      bool retain_as_published;
      uint8_t retain_handling;
      CachedSubscriber() : qos(0), no_local(false), retain_as_published(false), retain_handling(0)
      {
      }
    };
    struct TopicSubscriberCache
    {
      bool valid;
      const ConcurrentTopicTree* tree;
      uint64_t instance_id;
      uint64_t generation;
      std::string topic;
      std::vector<CachedSubscriber> subscribers;
      TopicSubscriberCache() : valid(false), tree(NULL), instance_id(0), generation(0) {}
    };
    static thread_local TopicSubscriberCache cache;
    const std::string topic_key = from_mqtt_string(topic);
    const ConcurrentTopicTree* tree = topic_tree_.get();
    const uint64_t instance_id = tree->instance_id();
    int attempt = 0;
    bool filled = false;
    while (!filled && attempt < 8) {
      const uint64_t generation = tree->match_generation();
      if (cache.valid && cache.tree == tree && cache.instance_id == instance_id &&
          cache.generation == generation && cache.topic == topic_key &&
          tree->match_snapshot_stable(generation)) {
        subscribers.reserve(cache.subscribers.size());
        for (size_t i = 0; i < cache.subscribers.size(); ++i) {
          const CachedSubscriber& cached = cache.subscribers[i];
          SubscriptionOptions options;
          options.qos = cached.qos;
          options.no_local = cached.no_local;
          options.retain_as_published = cached.retain_as_published;
          options.retain_handling = cached.retain_handling;
          subscribers.push_back(SubscriberInfo(to_mqtt_string(cached.client_id, global_allocator_),
                                               options, global_allocator_));
        }
        filled = true;
      } else {
        TopicMatchResult result(global_allocator_);
        ret = tree->find_subscribers(topic, result);
        if (MQ_FAIL(ret)) {
          LOG_ERROR("Failed to find topic subscribers: {}", ret);
          cache.valid = false;
          filled = true;
        } else if (!tree->match_snapshot_stable(generation)) {
          cache.valid = false;
          ++attempt;
        } else {
          subscribers.clear();
          subscribers.reserve(result.subscribers.size());
          cache.subscribers.clear();
          cache.subscribers.reserve(result.subscribers.size());
          for (const auto& subscriber : result.subscribers) {
            subscribers.push_back(subscriber);
            CachedSubscriber cached;
            cached.client_id = from_mqtt_string(subscriber.client_id);
            cached.qos = subscriber.qos;
            cached.no_local = subscriber.no_local;
            cached.retain_as_published = subscriber.retain_as_published;
            cached.retain_handling = subscriber.retain_handling;
            cache.subscribers.push_back(cached);
          }
          cache.valid = true;
          cache.tree = tree;
          cache.instance_id = instance_id;
          cache.generation = generation;
          cache.topic = topic_key;
          filled = true;
        }
      }
    }
    if (!filled) {
      cache.valid = false;
      TopicMatchResult result(global_allocator_);
      ret = tree->find_subscribers(topic, result);
      if (MQ_FAIL(ret)) {
        LOG_ERROR("Failed to find topic subscribers: {}", ret);
      } else {
        subscribers.reserve(result.subscribers.size());
        for (const auto& subscriber : result.subscribers) {
          subscribers.push_back(subscriber);
        }
      }
    }
  }

  return ret;
}

int GlobalSessionManager::get_topic_tree_stats(size_t& subscriber_count, size_t& node_count) const
{
  subscriber_count = 0;
  node_count = 0;

  if (!topic_tree_) {
    LOG_ERROR("Topic tree not initialized");
    return MQ_ERR_INTERNAL;
  }

  int ret = topic_tree_->get_total_subscribers(subscriber_count);
  if (MQ_FAIL(ret)) {
    LOG_ERROR("Failed to get subscriber count: {}", ret);
    return ret;
  }

  ret = topic_tree_->get_total_nodes(node_count);
  if (MQ_FAIL(ret)) {
    LOG_ERROR("Failed to get node count: {}", ret);
    return ret;
  }

  return MQ_SUCCESS;
}

int GlobalSessionManager::cleanup_topic_tree(size_t& cleaned_count) const
{
  cleaned_count = 0;

  if (!topic_tree_) {
    LOG_ERROR("Topic tree not initialized");
    return MQ_ERR_INTERNAL;
  }

  int ret = topic_tree_->cleanup_empty_nodes(cleaned_count);
  if (MQ_FAIL(ret)) {
    LOG_ERROR("Failed to cleanup topic tree: {}", ret);
    return ret;
  }

  if (cleaned_count > 0) {
    LOG_INFO("Cleaned up {} empty nodes from topic tree", cleaned_count);
  }

  return MQ_SUCCESS;
}

size_t GlobalSessionManager::get_thread_count() const
{
  ReadLockGuard lock(managers_mutex_);
  return thread_manager_array_.size();
}

int GlobalSessionManager::get_total_handler_count(size_t& total_count) const
{
  ReadLockGuard lock(managers_mutex_);

  total_count = 0;
  for (const ThreadLocalSessionManager* manager : thread_manager_array_) {
    total_count += manager->get_handler_count();
  }

  return MQ_SUCCESS;
}

int GlobalSessionManager::get_total_pending_message_count(size_t& total_count) const
{
  ReadLockGuard lock(managers_mutex_);

  total_count = 0;
  for (const ThreadLocalSessionManager* manager : thread_manager_array_) {
    total_count += manager->get_pending_message_count();
  }

  return MQ_SUCCESS;
}

void GlobalSessionManager::set_event_forwarding_service(
    events::EventForwardingService* forwarding_service)
{
  event_forwarding_service_ = forwarding_service;
  LOG_INFO("Event forwarding service set: {}", (forwarding_service ? "enabled" : "disabled"));
}

void GlobalSessionManager::trigger_login_event(const MQTTString& client_id,
                                               const MQTTString& username,
                                               const MQTTString& protocol_version, int keep_alive,
                                               bool clean_session, const MQTTString& client_ip,
                                               int client_port)
{
  if (!(!event_forwarding_service_ || !event_forwarding_service_->isEnabled())) {
    // Create login event data
    events::LoginEventData login_data;
    login_data.metadata = events::createEventMetadata(
        to_mqtt_string("mqtt_server", global_allocator_), client_id, client_ip, client_port);
    login_data.username = username;
    login_data.protocol_version = protocol_version;
    login_data.keep_alive = keep_alive;
    login_data.clean_session = clean_session;
    // Create and forward event
    auto event = events::createLoginEvent(login_data);
    if (!event_forwarding_service_->forwardEvent(event)) {
      LOG_DEBUG("Failed to forward login event for client: {}", from_mqtt_string(client_id));
    }
  }
}

void GlobalSessionManager::trigger_logout_event(const MQTTString& client_id,
                                                const MQTTString& reason,
                                                int session_duration_seconds, int64_t bytes_sent,
                                                int64_t bytes_received, int messages_sent,
                                                int messages_received, const MQTTString& client_ip,
                                                int client_port)
{
  if (!(!event_forwarding_service_ || !event_forwarding_service_->isEnabled())) {
    // Create logout event data
    events::LogoutEventData logout_data;
    logout_data.metadata = events::createEventMetadata(
        to_mqtt_string("mqtt_server", global_allocator_), client_id, client_ip, client_port);
    logout_data.reason = reason;
    logout_data.session_duration_seconds = session_duration_seconds;
    logout_data.bytes_sent = bytes_sent;
    logout_data.bytes_received = bytes_received;
    logout_data.messages_sent = messages_sent;
    logout_data.messages_received = messages_received;
    // Create and forward event
    auto event = events::createLogoutEvent(logout_data);
    if (!event_forwarding_service_->forwardEvent(event)) {
      LOG_DEBUG("Failed to forward logout event for client: {}", from_mqtt_string(client_id));
    }
  }
}

void GlobalSessionManager::trigger_publish_event(const MQTTString& client_id,
                                                 const MQTTString& topic, int qos, bool retain,
                                                 bool duplicate, int payload_size,
                                                 const MQTTVector<uint8_t>& payload,
                                                 const MQTTString& client_ip, int client_port)
{
  if (!(!event_forwarding_service_ || !event_forwarding_service_->isEnabled())) {
    // Create publish event data
    events::PublishEventData publish_data;
    publish_data.metadata = events::createEventMetadata(
        to_mqtt_string("mqtt_server", global_allocator_), client_id, client_ip, client_port);
    publish_data.topic = topic;
    publish_data.qos = qos;
    publish_data.retain = retain;
    publish_data.duplicate = duplicate;
    publish_data.payload_size = payload_size;
    // Only include payload if it's small (to save bandwidth)
    if (payload.size() <= 1024) {  // 1KB limit
      publish_data.payload = payload;
    }
    // Create and forward event
    auto event = events::createPublishEvent(publish_data);
    if (!event_forwarding_service_->forwardEvent(event)) {
      LOG_DEBUG("Failed to forward publish event for client: {}, topic: {}",
                from_mqtt_string(client_id), from_mqtt_string(topic));
    }
  }
}

//==============================================================================
// 路由客户端相关方法实现
//==============================================================================

void GlobalSessionManager::set_router_client(std::unique_ptr<MQTTRouterRpcClient> router_client)
{
  router_client_ = std::move(router_client);
  if (router_client_.get() != NULL) {
    (void)router_client_->set_cluster_config(cluster_config_);
  }
  LOG_INFO("Router client set for GlobalSessionManager");
}

int GlobalSessionManager::set_cluster_config(const ClusterConfig& cluster_config)
{
  int ret = MQ_SUCCESS;
  cluster_config_ = cluster_config;

  if (router_client_.get() != NULL) {
    ret = router_client_->set_cluster_config(cluster_config_);
  }

  if (MQ_SUCCESS == ret && !cluster_config_.server_id.empty()) {
    server_id_ = to_mqtt_string(cluster_config_.server_id, global_allocator_);
  }

  if (MQ_SUCCESS == ret) {
    if (cluster_config_.cluster_enabled) {
      if (!forwarding_client_) {
        ForwardingConnectionPool::Config pool_config;
        pool_config.pool_size_per_target = cluster_config_.forwarding_pool_size;
        pool_config.idle_timeout_ms = cluster_config_.forwarding_idle_timeout_ms;
        forwarding_pool_.reset(new ForwardingConnectionPool(global_allocator_, pool_config));
        forwarding_client_.reset(
            new MQTTForwardingRpcClient(global_allocator_, forwarding_pool_.get()));
      }
      if (forwarding_service_) {
        (void)forwarding_service_->stop();
        forwarding_service_.reset(nullptr);
      }
      forwarding_service_.reset(new MQTTForwardingService(global_allocator_, this,
                                                          cluster_config_.forwarding_host,
                                                          cluster_config_.forwarding_port));
      ret = forwarding_service_->start();
      if (MQ_FAIL(ret)) {
        forwarding_service_.reset(nullptr);
        forwarding_client_.reset(nullptr);
        forwarding_pool_.reset(nullptr);
      }
    } else {
      if (forwarding_service_) {
        (void)forwarding_service_->stop();
        forwarding_service_.reset(nullptr);
      }
      forwarding_client_.reset(nullptr);
      forwarding_pool_.reset(nullptr);
    }
  }

  return ret;
}

MQTTRouterRpcClient* GlobalSessionManager::get_router_client() const
{
  return router_client_.get();
}

void GlobalSessionManager::set_server_id(const MQTTString& server_id)
{
  server_id_ = server_id;
  LOG_INFO("Server ID set to: {}", from_mqtt_string(server_id));
}

const MQTTString& GlobalSessionManager::get_server_id() const
{
  return server_id_;
}

int GlobalSessionManager::register_with_router()
{
  int ret = MQ_SUCCESS;
  bool is_connected = false;
  MQTTRouterRpcClient::NodeAuthRequest request(global_allocator_);
  MQTTRouterRpcClient::NodeAuthResponse response(global_allocator_);

  if (!cluster_config_.cluster_enabled) {
    ret = MQ_SUCCESS;
  } else if (router_client_.get() == NULL) {
    ret = MQ_ERR_INVALID_STATE;
  } else if (MQ_FAIL(router_client_->get_connection_state(is_connected))) {
  } else if (!is_connected) {
    ret = MQ_ERR_ROUTER_NOT_CONNECTED;
  } else {
    request.server_id = to_mqtt_string(cluster_config_.server_id, global_allocator_);
    request.token = to_mqtt_string(cluster_config_.server_token, global_allocator_);
    request.timestamp_ms =
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count());
    request.nonce = to_mqtt_string(
        cluster_config_.server_id + "-" + std::to_string(request.timestamp_ms), global_allocator_);
    request.host = to_mqtt_string(cluster_config_.forwarding_host, global_allocator_);
    request.port = cluster_config_.router_port;
    request.forwarding_port = cluster_config_.forwarding_port;
    ret = router_client_->authenticate_node(request, response);
  }

  return ret;
}

int GlobalSessionManager::heartbeat_with_router()
{
  int ret = MQ_SUCCESS;

  if (!cluster_config_.cluster_enabled) {
    ret = MQ_SUCCESS;
  } else if (router_client_.get() == NULL) {
    ret = MQ_ERR_INVALID_STATE;
  } else {
    ret = router_client_->heartbeat();
  }

  return ret;
}

int GlobalSessionManager::notify_router_client_connect(const MQTTString& client_id,
                                                       const MQTTString& username,
                                                       uint32_t protocol_version,
                                                       uint32_t keep_alive, bool clean_session)
{
  int ret = MQ_SUCCESS;
  MQTTRouterRpcClient::ClientConnectRequest request(global_allocator_);

  if (router_client_.get() == NULL) {
    ret = MQ_SUCCESS;
  } else {
    request.server_id = server_id_;
    request.client_id = client_id;
    request.username = username;
    request.protocol_version = protocol_version;
    request.keep_alive = keep_alive;
    request.clean_session = clean_session;
    ret = router_client_->client_connect_async(request);
  }

  return ret;
}

int GlobalSessionManager::notify_router_client_disconnect(const MQTTString& client_id,
                                                          const MQTTString& disconnect_reason)
{
  int ret = MQ_SUCCESS;
  MQTTRouterRpcClient::ClientDisconnectRequest request(global_allocator_);

  if (router_client_.get() == NULL) {
    ret = MQ_SUCCESS;
  } else {
    request.server_id = server_id_;
    request.client_id = client_id;
    request.disconnect_reason = disconnect_reason;
    ret = router_client_->client_disconnect_async(request);
  }

  return ret;
}

int GlobalSessionManager::subscribe_topic_with_router(const MQTTString& topic_filter,
                                                      const MQTTString& client_id, uint8_t qos)
{
  SubscriptionOptions options;
  options.qos = qos;
  return subscribe_topic_with_router(topic_filter, client_id, options);
}

int GlobalSessionManager::subscribe_topic_with_router(const MQTTString& topic_filter,
                                                      const MQTTString& client_id,
                                                      const SubscriptionOptions& options)
{
  return subscribe_topic_cluster(topic_filter, client_id, options);
}

int GlobalSessionManager::subscribe_topic_cluster(const MQTTString& topic_filter,
                                                  const MQTTString& client_id, uint8_t qos)
{
  SubscriptionOptions options;
  options.qos = qos;
  return subscribe_topic_cluster(topic_filter, client_id, options);
}

int GlobalSessionManager::announce_subscription_to_router(const MQTTString& topic_filter,
                                                          const MQTTString& client_id,
                                                          const SubscriptionOptions& options)
{
  int ret = 0;
  if (router_client_.get() == NULL) {
    ret = MQ_SUCCESS;
  } else {
    // Router RPC stays QoS-only; cluster delivery does not carry No Local / RAP.
    MQTTRouterRpcClient::SubscribeRequest request(global_allocator_);
    request.server_id = server_id_;
    request.client_id = client_id;
    request.topic_filter = topic_filter;
    request.qos = options.qos;
    if (cluster_config_.cluster_enabled) {
      ret = router_client_->subscribe(request);
    } else {
      ret = router_client_->subscribe_async(request);
    }
  }
  return ret;
}

int GlobalSessionManager::subscribe_topic_cluster(const MQTTString& topic_filter,
                                                  const MQTTString& client_id,
                                                  const SubscriptionOptions& options)
{
  // Do not replace an existing local filter until router admission succeeds.
  // A failed re-SUBSCRIBE must retain its previous QoS and routing entry.
  const int ret = announce_subscription_to_router(topic_filter, client_id, options);
  if (MQ_SUCCESS != ret)
    return ret;
  return subscribe_topic(topic_filter, client_id, options);
}

int GlobalSessionManager::unsubscribe_topic_with_router(const MQTTString& topic_filter,
                                                        const MQTTString& client_id)
{
  int ret = MQ_SUCCESS;
  ret = unsubscribe_topic_cluster(topic_filter, client_id);
  return ret;
}

int GlobalSessionManager::unsubscribe_topic_cluster(const MQTTString& topic_filter,
                                                    const MQTTString& client_id)
{
  int ret = MQ_SUCCESS;
  MQTTRouterRpcClient::UnsubscribeRequest request(global_allocator_);
  bool strict_cluster_mode = false;

  if (router_client_.get() == NULL) {
    ret = unsubscribe_topic(topic_filter, client_id);
  } else {
    strict_cluster_mode = cluster_config_.cluster_enabled;
    request.server_id = server_id_;
    request.client_id = client_id;
    request.topic_filter = topic_filter;
    if (strict_cluster_mode) {
      std::vector<SubscriberInfo> subscribers;
      ret = find_topic_subscribers(topic_filter, subscribers);
      SubscriptionOptions restored;
      if (MQ_SUCCESS == ret) {
        for (size_t i = 0; i < subscribers.size(); ++i) {
          if (subscribers[i].client_id == client_id) {
            restored.qos = subscribers[i].qos;
            restored.no_local = subscribers[i].no_local;
            restored.retain_as_published = subscribers[i].retain_as_published;
            restored.retain_handling = subscribers[i].retain_handling;
            break;
          }
        }
        ret = unsubscribe_topic(topic_filter, client_id);
        if (MQ_SUCCESS == ret) {
          ret = router_client_->unsubscribe(request);
          if (MQ_SUCCESS != ret) {
            int restore_ret = subscribe_topic(topic_filter, client_id, restored);
            if (MQ_SUCCESS != restore_ret) {
              LOG_WARN(
                  "Failed to restore local subscription after router unsubscribe failure, "
                  "topic={}, client_id={}, restore_ret={}",
                  from_mqtt_string(topic_filter), from_mqtt_string(client_id), restore_ret);
            }
          }
        }
      }
    } else {
      ret = router_client_->unsubscribe_async(request);
      if (MQ_SUCCESS == ret) {
        ret = unsubscribe_topic(topic_filter, client_id);
      }
    }
  }

  return ret;
}

int GlobalSessionManager::forward_publish_via_router(const MQTTString& topic,
                                                     const PublishPacket& packet,
                                                     const MQTTString& sender_client_id)
{
  FanoutResult fanout;
  return forward_publish_via_router(topic, packet, sender_client_id, fanout);
}

int GlobalSessionManager::forward_publish_via_router(const MQTTString& topic,
                                                     const PublishPacket& packet,
                                                     const MQTTString& sender_client_id,
                                                     FanoutResult& fanout, int backpressure_wait_ms)
{
  int ret = MQ_SUCCESS;
  int delivered_count = 0;
  ret = forward_publish_cluster(topic, packet, sender_client_id, delivered_count, fanout,
                                backpressure_wait_ms);
  return ret;
}

void account_remote_delivery(int& delivered_count, int remote_delivered_count, FanoutResult& fanout)
{
  if (delivered_count >= 0 && remote_delivered_count > 0) {
    delivered_count += remote_delivered_count;
    fanout.remote_forwarded = true;
    fanout.accepted += static_cast<uint32_t>(remote_delivered_count);
  }
}

int GlobalSessionManager::forward_publish_cluster(const MQTTString& topic,
                                                  const PublishPacket& packet,
                                                  const MQTTString& sender_client_id,
                                                  int& delivered_count)
{
  FanoutResult fanout;
  return forward_publish_cluster(topic, packet, sender_client_id, delivered_count, fanout);
}

int GlobalSessionManager::forward_publish_cluster(const MQTTString& topic,
                                                  const PublishPacket& packet,
                                                  const MQTTString& sender_client_id,
                                                  int& delivered_count, FanoutResult& fanout,
                                                  int backpressure_wait_ms)
{
  int ret = MQ_SUCCESS;
  MQTTRouterRpcClient::RoutePublishRequest request(global_allocator_);
  MQTTRouterRpcClient::RouteTargetVector targets{
      MQTTSTLAllocator<MQTTRouterRpcClient::RouteTarget>(global_allocator_)};
  bool router_enabled = false;
  bool strict_cluster_mode = false;

  delivered_count =
      forward_publish_by_topic(topic, packet, sender_client_id, fanout, backpressure_wait_ms);
  router_enabled = (router_client_.get() != NULL);
  strict_cluster_mode = cluster_config_.cluster_enabled;
  if (!router_enabled) {
    ret = delivered_count;
  } else {
    request.topic = topic;
    request.qos = packet.qos;
    request.retain = packet.retain;
    request.publisher_server_id = server_id_;
    request.publisher_client_id = sender_client_id;
    request.message_id = 0;
    request.trace_id = to_mqtt_string(
        from_mqtt_string(server_id_) + ":" + from_mqtt_string(sender_client_id), global_allocator_);
    if (!packet.payload.empty()) {
      request.payload = packet.payload;
    }
    ret = router_client_->route_publish(request, targets);
    if (MQ_ERR_ROUTER_ROUTE_EMPTY == ret) {
      ret = delivered_count;
    } else if (MQ_SUCCESS == ret) {
      for (size_t i = 0; MQ_SUCCESS == ret && i < targets.size(); ++i) {
        int remote_delivered_count = 0;
        if (forwarding_client_.get() == NULL) {
          if (strict_cluster_mode) {
            ret = MQ_ERR_FORWARD_TARGET_INVALID;
          }
        } else {
          bool has_message_expiry = false;
          int64_t expiry_deadline_unix_ms = 0;
          if (packet.properties.has_message_expiry_interval) {
            has_message_expiry = true;
            const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count();
            expiry_deadline_unix_ms =
                packet.properties.message_expiry_interval == 0
                    ? now_ms - 1
                    : now_ms +
                          static_cast<int64_t>(packet.properties.message_expiry_interval) * 1000;
          }
          ret = forwarding_client_->forward_publish(
              from_mqtt_string(targets[i].host), targets[i].forwarding_port, server_id_,
              sender_client_id, topic, packet.payload, packet.qos, packet.retain,
              request.message_id, request.trace_id, remote_delivered_count, has_message_expiry,
              expiry_deadline_unix_ms);
          if (MQ_SUCCESS == ret) {
            account_remote_delivery(delivered_count, remote_delivered_count, fanout);
          }
        }
      }
      if (MQ_SUCCESS == ret) {
        ret = delivered_count;
      }
    }
  }

  return ret;
}

bool GlobalSessionManager::is_router_available() const
{
  return router_client_ && router_client_->is_connected();
}

}  // namespace mqtt
