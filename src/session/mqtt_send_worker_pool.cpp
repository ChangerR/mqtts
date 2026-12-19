#include "mqtt_send_worker_pool.h"
#include <algorithm>
#include <utility>
#include "logger.h"
#include "mqtt_protocol_handler.h"
#include "mqtt_session_info.h"
#include "mqtt_session_manager_v2.h"

namespace mqtt {

WorkerSendTask::WorkerSendTask(const WorkerSendTask& other)
    : shared_content(other.shared_content),
      target_client_id(other.target_client_id),
      enqueue_time(other.enqueue_time),
      retry_after(other.retry_after),
      authorization(other.authorization),
      budget(other.budget),
      backlog_key(other.backlog_key),
      ticket(other.ticket),
      window_delay_counted(other.window_delay_counted),
      quota_held(false),
      quota_owner(NULL)
{
}

WorkerSendTask& WorkerSendTask::operator=(const WorkerSendTask& other)
{
  if (this != &other) {
    if (quota_held && quota_owner != NULL) {
      quota_held = false;
      ThreadLocalSessionManager* owner = quota_owner;
      quota_owner = NULL;
      owner->release_queued(budget);
    }
    shared_content = other.shared_content;
    target_client_id = other.target_client_id;
    enqueue_time = other.enqueue_time;
    retry_after = other.retry_after;
    authorization = other.authorization;
    budget = other.budget;
    backlog_key = other.backlog_key;
    ticket = other.ticket;
    window_delay_counted = other.window_delay_counted;
    quota_held = false;
    quota_owner = NULL;
  }
  return *this;
}

WorkerSendTask::WorkerSendTask(WorkerSendTask&& other)
    : shared_content(std::move(other.shared_content)),
      target_client_id(std::move(other.target_client_id)),
      enqueue_time(other.enqueue_time),
      retry_after(other.retry_after),
      authorization(std::move(other.authorization)),
      budget(std::move(other.budget)),
      backlog_key(std::move(other.backlog_key)),
      ticket(other.ticket),
      window_delay_counted(other.window_delay_counted),
      quota_held(false),
      quota_owner(NULL)
{
  quota_held = other.quota_held;
  quota_owner = other.quota_owner;
  other.quota_held = false;
  other.quota_owner = NULL;
}

WorkerSendTask& WorkerSendTask::operator=(WorkerSendTask&& other)
{
  if (this != &other) {
    if (quota_held && quota_owner != NULL) {
      quota_held = false;
      ThreadLocalSessionManager* owner = quota_owner;
      quota_owner = NULL;
      owner->release_queued(budget);
    }
    shared_content = std::move(other.shared_content);
    target_client_id = std::move(other.target_client_id);
    enqueue_time = other.enqueue_time;
    retry_after = other.retry_after;
    authorization = std::move(other.authorization);
    budget = std::move(other.budget);
    backlog_key = std::move(other.backlog_key);
    ticket = other.ticket;
    window_delay_counted = other.window_delay_counted;
    quota_held = other.quota_held;
    quota_owner = other.quota_owner;
    other.quota_held = false;
    other.quota_owner = NULL;
  }
  return *this;
}

WorkerSendTask::~WorkerSendTask()
{
  if (quota_held && quota_owner != NULL) {
    quota_held = false;
    ThreadLocalSessionManager* owner = quota_owner;
    quota_owner = NULL;
    owner->release_queued(budget);
  }
}

SendWorkerPool::SendWorkerPool(size_t worker_count, size_t max_queue_size)
    : worker_count_(worker_count),
      max_queue_size_(max_queue_size),
      running_(false),
      should_stop_(false),
      session_manager_(nullptr)
{
  workers_.reserve(worker_count_);
  for (size_t i = 0; i < worker_count_; ++i) {
    workers_.emplace_back(std::unique_ptr<WorkerData>(new WorkerData()));
  }

  LOG_INFO("SendWorkerPool created with {} workers, max queue size: {}", worker_count_,
           max_queue_size_);
}

SendWorkerPool::~SendWorkerPool()
{
  stop();
  LOG_INFO("SendWorkerPool destroyed");
}

int SendWorkerPool::start()
{
  if (running_.load()) {
    LOG_WARN("SendWorkerPool already running");
    return MQ_SUCCESS;
  }

  should_stop_.store(false);
  owner_thread_ = std::this_thread::get_id();

  // 创建Worker协程任务
  for (size_t i = 0; i < worker_count_; ++i) {
    // 创建Worker上下文结构
    struct WorkerContext
    {
      SendWorkerPool* pool;
      size_t worker_id;
    };

    WorkerContext* ctx = new WorkerContext{this, i};

    workers_[i]->worker_task = runtime::current_runtime().spawn(
        [](void* arg) -> void* {
          WorkerContext* ctx = static_cast<WorkerContext*>(arg);
          ctx->pool->worker_main(ctx->worker_id);
          delete ctx;
          return nullptr;
        },
        ctx, 128 * 1024);

    if (!workers_[i]->worker_task.is_valid()) {
      LOG_ERROR("Failed to create worker task {}", i);
      delete ctx;
      // spawn() already started the previous workers, so they have to be shut
      // down explicitly: running_ is still false and stop() cannot do it.
      shutdown_workers();
      return MQ_ERR_MEMORY_ALLOC;
    }
  }

  running_.store(true);

  LOG_INFO("SendWorkerPool started with {} workers", worker_count_);
  return MQ_SUCCESS;
}

void SendWorkerPool::shutdown_workers()
{
  should_stop_.store(true);
  // 协程条件变量和协程栈都只能由创建它们的线程操作：从其他线程唤醒会把Worker协程
  // 调度到错误的线程上，释放协程栈则会与归属线程竞争。因此跨线程停止时只设置停止
  // 标志并放弃句柄，由归属线程的事件循环收尾。
  const bool on_owner_thread = (owner_thread_ == std::this_thread::get_id());
  if (!on_owner_thread) {
    for (size_t i = 0; i < worker_count_; ++i) {
      workers_[i]->worker_task.release();
    }
    LOG_WARN("SendWorkerPool stopped from a foreign thread; worker tasks were detached");
  } else {
    // 通知所有Worker停止
    for (size_t i = 0; i < worker_count_; ++i) {
      workers_[i]->task_available.broadcast();
    }
    // 等待所有Worker协程结束
    for (size_t i = 0; i < worker_count_; ++i) {
      if (workers_[i]->worker_task.is_valid() && workers_[i]->worker_task.join(1000) != 0) {
        LOG_WARN("Worker {} did not stop before timeout; detaching task", i);
      }
      workers_[i]->worker_task.release();
    }
  }
}

void SendWorkerPool::stop()
{
  bool has_worker_tasks = false;
  for (size_t i = 0; i < worker_count_; ++i) {
    if (workers_[i]->worker_task.is_valid()) {
      has_worker_tasks = true;
      break;
    }
  }
  if (!(!running_.load() && !has_worker_tasks)) {
    shutdown_workers();
    // 清空所有队列
    for (size_t i = 0; i < worker_count_; ++i) {
      CoroLockGuard lock(&workers_[i]->queue_mutex);  // 使用协程锁
      while (!workers_[i]->task_queue.empty()) {
        workers_[i]->task_queue.pop();
      }
      workers_[i]->pending_count = 0;
      workers_[i]->client_order.clear();
    }
    running_.store(false);
    LOG_INFO("SendWorkerPool stopped");
  }
}

int SendWorkerPool::submit_task(WorkerSendTask& task)
{
  int ret = MQ_SUCCESS;
  if (!running_.load()) {
    ret = MQ_ERR_INVALID_ARGS;
  } else {
    const size_t worker_id = select_worker(task.get_target_client_id());
    WorkerData* worker = workers_[worker_id].get();
    if (task.backlog_key.empty()) {
      task.backlog_key = from_mqtt_string(task.get_target_client_id());
    }
    {
      CoroLockGuard lock(&worker->queue_mutex);
      if (worker->pending_count >= max_queue_size_) {
        LOG_WARN("Worker {} queue full, dropping task for client: {}", worker_id, task.backlog_key);
        ret = MQ_ERR_TIMEOUT_V2;
      } else {
        const uint64_t ticket = ++worker->next_ticket;
        worker->task_queue.push(std::move(task));
        WorkerSendTask& queued_task = worker->task_queue.back();
        queued_task.ticket = ticket;
        worker->client_order[queued_task.backlog_key].push_back(ticket);
        ++worker->pending_count;
      }
    }
    if (ret == MQ_SUCCESS) {
      worker->task_available.signal();
      total_submitted_.fetch_add(1);
    }
  }
  return ret;
}

size_t SendWorkerPool::free_capacity_for(const MQTTString& client_id) const
{
  size_t ret = 0;
  if (!running_.load() || workers_.empty()) {
    ret = 0;
  } else {
    const size_t worker_id = select_worker(client_id);
    const size_t pending = workers_[worker_id]->pending_count.load();
    ret = pending >= max_queue_size_ ? 0 : max_queue_size_ - pending;
  }
  return ret;
}

size_t SendWorkerPool::worker_index_for(const MQTTString& client_id) const
{
  return select_worker(client_id);
}

SendWorkerPool::Statistics SendWorkerPool::get_statistics() const
{
  Statistics stats = {};
  stats.total_submitted = total_submitted_.load();
  stats.avg_processing_time_ms = avg_processing_time_ms_.load();

  for (size_t i = 0; i < worker_count_; ++i) {
    stats.total_processed += workers_[i]->processed_count.load();
    stats.total_failed += workers_[i]->failed_count.load();

    stats.pending_tasks += workers_[i]->pending_count.load();
  }

  return stats;
}

void SendWorkerPool::worker_main(size_t worker_id)
{
  LOG_INFO("Worker {} started", worker_id);

  WorkerData* worker = workers_[worker_id].get();
  size_t deferred_scanned = 0;

  while (!should_stop_.load()) {
    WorkerSendTask task;
    bool has_task = false;

    // 从队列中获取任务
    {
      CoroLockGuard lock(&worker->queue_mutex);  // 使用协程锁
      if (!worker->task_queue.empty()) {
        task = std::move(worker->task_queue.front());
        worker->task_queue.pop();
        has_task = true;
      }
    }

    if (has_task) {
      // 处理任务
      auto start_time = std::chrono::steady_clock::now();
      const std::string& client = task.backlog_key;
      bool behind_head = false;
      bool head_window_blocked = false;
      {
        CoroLockGuard lock(&worker->queue_mutex);
        const auto order = worker->client_order.find(client);
        behind_head = order != worker->client_order.end() && order->second.front() != task.ticket;
        head_window_blocked = worker->window_blocked.count(client) != 0;
      }
      const bool too_early = start_time < task.retry_after;
      const int result = behind_head || too_early ? MQ_ERR_AUTH_PENDING : process_send_task(task, worker_id);
      auto end_time = std::chrono::steady_clock::now();

      if (result == MQ_ERR_AUTH_PENDING || result == MQ_ERR_INFLIGHT_WINDOW) {
        // 授权未完成和出站窗口满都把任务按 ticket 顺序放回队尾，短暂后再试。
        // 每条消息只在第一次被窗口挡住时记一次延迟，5 ms 一次的重试不算新的延迟。
        if (!behind_head && !too_early) {
          task.retry_after = end_time + std::chrono::milliseconds(5);
          if (result == MQ_ERR_INFLIGHT_WINDOW && !task.window_delay_counted) {
            task.window_delay_counted = true;
            if (session_manager_) {
              session_manager_->protocol_counters().inflight_window_delays.fetch_add(
                  1, std::memory_order_relaxed);
            }
          }
        }
        // 接收窗口堵住时不要沿用最初入队时间，否则慢确认会把还没发出的 QoS 报文判成过期。
        // 排在被窗口挡住的队头后面的任务同样还没轮到，也一起刷新。
        if (result == MQ_ERR_INFLIGHT_WINDOW && task.budget) {
          const int64_t now_ms =
              std::chrono::duration_cast<std::chrono::milliseconds>(end_time.time_since_epoch())
                  .count();
          task.budget->last_stall_ms.store(now_ms, std::memory_order_release);
        }
        if (result == MQ_ERR_INFLIGHT_WINDOW || (behind_head && head_window_blocked)) {
          task.enqueue_time = end_time;
        }
        {
          CoroLockGuard lock(&worker->queue_mutex);
          if (result == MQ_ERR_INFLIGHT_WINDOW) {
            worker->window_blocked.insert(client);
          }
          worker->task_queue.push(std::move(task));
        }
        if (++deferred_scanned >= worker->pending_count.load()) {
          deferred_scanned = 0;
          worker->task_available.wait(1);
        }
        continue;
      }
      deferred_scanned = 0;
      {
        CoroLockGuard lock(&worker->queue_mutex);
        const auto order = worker->client_order.find(client);
        if (order != worker->client_order.end()) {
          order->second.pop_front();
          if (order->second.empty()) worker->client_order.erase(order);
        }
        worker->window_blocked.erase(client);
        --worker->pending_count;
      }
      if (session_manager_) {
        session_manager_->on_send_task_done(worker_id, task);
      }

      // 更新统计信息
      const int completed = result == MQ_ERR_PACKET_DROPPED ? MQ_SUCCESS : result;
      if (completed == MQ_SUCCESS) {
        worker->processed_count.fetch_add(1);
      } else {
        worker->failed_count.fetch_add(1);
      }

      // 更新平均处理时间
      auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end_time - start_time);
      double processing_time_ms = duration.count() / 1000.0;
      {
        CoroLockGuard stats_lock(&stats_mutex_);  // 使用协程锁
        double current_avg = avg_processing_time_ms_.load();
        double new_avg = (current_avg * 0.9) + (processing_time_ms * 0.1);  // 指数移动平均
        avg_processing_time_ms_.store(new_avg);
      }
    } else {
      // 没有任务，等待新任务到达
      worker->task_available.wait(100);  // 100ms超时
    }
  }

  LOG_INFO("Worker {} stopped", worker_id);
}

int SendWorkerPool::process_send_task(WorkerSendTask& task, size_t worker_id)
{
  int ret = MQ_SUCCESS;
  if (!session_manager_) {
    LOG_ERROR("Worker {}: session manager not available", worker_id);
    ret = MQ_ERR_INVALID_STATE;
  } else {
    try {
      SafeHandlerRef safe_handler = session_manager_->get_safe_handler(task.get_target_client_id());
      if (!safe_handler.is_valid()) {
        session_manager_->note_handler_not_found(task.get_target_client_id(),
                                                 static_cast<int>(worker_id));
        ret = MQ_ERR_SESSION_INVALID_HANDLER;
      } else if (!task.is_valid()) {
        LOG_ERROR("Worker {}: invalid task for client: {}", worker_id,
                  from_mqtt_string(task.target_client_id));
        ret = MQ_ERR_PARAM_V2;
      } else {
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        const int64_t queue_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - task.enqueue_time).count();
        if (task.get_qos() == 0 && queue_ms > 5000) {
          LOG_WARN("Worker {}: task expired (waited {}ms) for client: {}", worker_id, queue_ms,
                   from_mqtt_string(task.get_target_client_id()));
          session_manager_->protocol_counters().publish_target_rejects.fetch_add(
              1, std::memory_order_relaxed);
          ret = MQ_ERR_TIMEOUT_V2;
        } else if (task.shared_content->has_absolute_expiry &&
                   now >= task.shared_content->absolute_expiry) {
          ret = MQ_SUCCESS;
        } else {
          if (task.shared_content->has_absolute_expiry) {
            const int64_t remain_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          task.shared_content->absolute_expiry - now)
                                          .count();
            const uint32_t seconds = static_cast<uint32_t>((remain_ms + 999) / 1000);
            task.shared_content->properties.has_message_expiry_interval = true;
            task.shared_content->properties.message_expiry_interval = seconds == 0 ? 1 : seconds;
          }
          MQTTProtocolHandler* handler = safe_handler.get();
          const int result = handler->send_publish(task.get_topic(), task.get_payload(),
                                                   task.get_qos(), task.is_retain(), task.is_dup(),
                                                   task.get_properties(), &task.authorization);
          if (result == MQ_ERR_AUTH_PENDING || result == MQ_ERR_INFLIGHT_WINDOW ||
              result == MQ_ERR_PACKET_DROPPED || result == MQ_SUCCESS) {
            if (result == MQ_SUCCESS) {
              LOG_DEBUG(
                  "Worker {}: successfully sent shared message to client: {} (topic: {}, queue "
                  "time: {}ms)",
                  worker_id, from_mqtt_string(task.get_target_client_id()),
                  from_mqtt_string(task.get_topic()), queue_ms);
            }
            ret = result;
          } else {
            LOG_ERROR(
                "Worker {}: failed to send shared message to client: {}, error: {} (topic: {}, "
                "queue time: {}ms)",
                worker_id, from_mqtt_string(task.get_target_client_id()), result,
                from_mqtt_string(task.get_topic()), queue_ms);
            ret = result;
          }
        }
      }
    } catch (const std::exception& e) {
      LOG_ERROR("Worker {}: exception processing task for client {}: {}", worker_id,
                from_mqtt_string(task.get_target_client_id()), e.what());
      ret = MQ_ERR_INTERNAL;
    }
  }
  return ret;
}

size_t SendWorkerPool::select_worker(const MQTTString& client_id) const
{
  return std::hash<std::string>()(from_mqtt_string(client_id)) % worker_count_;
}

}  // namespace mqtt
