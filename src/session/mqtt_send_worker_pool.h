#ifndef MQTT_SEND_WORKER_POOL_H
#define MQTT_SEND_WORKER_POOL_H

#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "mqtt_coroutine_utils.h"
#include "mqtt_define.h"
#include "mqtt_message_queue.h"
#include "mqtt_packet.h"
#include "mqtt_stl_allocator.h"

namespace mqtt {

namespace auth { class AuthorizationRequest; }

// 前向声明
class ThreadLocalSessionManager;

/**
 * @brief Worker发送任务结构
 * 使用共享消息内容，提高内存效率和转发性能
 */
struct WorkerSendTask
{
  // 共享的消息内容（包含topic, payload, qos, retain, dup, properties, sender_client_id等）
  SharedMessageContentPtr shared_content;

  // 目标客户端信息
  MQTTString target_client_id;

  // 任务时间戳
  std::chrono::steady_clock::time_point enqueue_time;
  std::chrono::steady_clock::time_point retry_after;
  std::shared_ptr<auth::AuthorizationRequest> authorization;
  std::shared_ptr<SessionQueueBudget> budget;
  // 提交时写好，完成路径不再从 MQTTString 现造一份。
  std::string backlog_key;
  uint64_t ticket;
  bool window_delay_counted;
  // 拷贝不带走配额，移动才转移。析构时若仍持有则归还。
  bool quota_held;
  ThreadLocalSessionManager* quota_owner;

  WorkerSendTask()
      : enqueue_time(std::chrono::steady_clock::now()),
        ticket(0),
        window_delay_counted(false),
        quota_held(false),
        quota_owner(NULL)
  {
  }

  // 从共享内容创建任务
  WorkerSendTask(const SharedMessageContentPtr& content, const MQTTString& target)
      : shared_content(content),
        target_client_id(target),
        enqueue_time(std::chrono::steady_clock::now()),
        ticket(0),
        window_delay_counted(false),
        quota_held(false),
        quota_owner(NULL)
  {
  }

  // 从 PendingMessage 夺走配额。入队时间沿用收件箱里的时刻。
  WorkerSendTask(PendingMessage& pending_msg)
      : shared_content(pending_msg.content),
        target_client_id(pending_msg.get_target_client_id()),
        enqueue_time(pending_msg.enqueue_time),
        budget(pending_msg.budget),
        ticket(0),
        window_delay_counted(false),
        quota_held(pending_msg.quota_held),
        quota_owner(pending_msg.quota_owner)
  {
    pending_msg.quota_held = false;
    pending_msg.quota_owner = NULL;
  }

  WorkerSendTask(const WorkerSendTask& other);
  WorkerSendTask& operator=(const WorkerSendTask& other);
  WorkerSendTask(WorkerSendTask&& other);
  WorkerSendTask& operator=(WorkerSendTask&& other);
  ~WorkerSendTask();

  // 便利访问方法
  const MQTTString& get_topic() const { return shared_content->topic_name; }
  const MQTTByteVector& get_payload() const { return shared_content->payload; }
  uint8_t get_qos() const { return shared_content->qos; }
  bool is_retain() const { return shared_content->retain; }
  bool is_dup() const { return shared_content->dup; }
  const Properties& get_properties() const { return shared_content->properties; }
  const MQTTString& get_sender_client_id() const { return shared_content->sender_client_id; }
  const MQTTString& get_target_client_id() const { return target_client_id; }

  // 检查任务是否有效
  bool is_valid() const { return shared_content.is_valid(); }
};

/**
 * @brief 协程友好的发送调度池
 *
 * 专门负责执行实际的消息发送操作，避免在主事件循环中阻塞
 * 使用运行时抽象的协程任务和同步原语；不是OS线程池。
 */
class SendWorkerPool
{
 public:
  /**
   * @brief 构造函数
   * @param worker_count Worker协程数量
   * @param max_queue_size 每个Worker的最大队列长度
   */
  explicit SendWorkerPool(size_t worker_count = 4, size_t max_queue_size = 1000);

  /**
   * @brief 析构函数
   */
  ~SendWorkerPool();

  /**
   * @brief 启动Worker池
   * @return 0成功，非0失败
   */
  int start();

  /**
   * @brief 停止Worker池
   */
  void stop();

  /**
   * @brief 提交发送任务
   * @param task 发送任务
   * @return 0成功，非0失败
   */
  int submit_task(WorkerSendTask& task);

  // Remaining slots on the worker that would receive this client_id.
  // Clients are sticky-hashed; a single hot subscriber uses one worker
  // (max_queue_size_), so a drain batch must not exceed this.
  size_t free_capacity_for(const MQTTString& client_id) const;
  size_t worker_index_for(const MQTTString& client_id) const;
  size_t worker_count() const { return worker_count_; }

  /**
   * @brief 获取统计信息
   */
  struct Statistics
  {
    size_t total_submitted;
    size_t total_processed;
    size_t total_failed;
    size_t pending_tasks;
    double avg_processing_time_ms;
  };

  Statistics get_statistics() const;

  /**
   * @brief 检查是否运行中
   */
  bool is_running() const { return running_.load(); }

  /**
   * @brief 设置会话管理器引用
   * @param session_manager 会话管理器指针
   */
  void set_session_manager(ThreadLocalSessionManager* session_manager)
  {
    session_manager_ = session_manager;
  }

 private:
  struct WorkerData
  {
    std::queue<WorkerSendTask> task_queue;
    mutable CoroMutex queue_mutex;  // 使用协程锁
    CoroCondition task_available;
    std::atomic<size_t> processed_count{0};
    std::atomic<size_t> failed_count{0};
    std::atomic<size_t> pending_count{0};
    uint64_t next_ticket = 0;
    // Ticket order also covers messages arriving while the head is deferred.
    std::unordered_map<std::string, std::deque<uint64_t>> client_order;
    // Clients whose head task waits for the receive window; their queued tasks
    // are not aging while they cannot be sent.
    std::unordered_set<std::string> window_blocked;
    runtime::TaskHandle worker_task;
  };

  /**
   * @brief Worker协程主函数
   * @param worker_id Worker ID
   */
  void worker_main(size_t worker_id);

  /**
   * @brief 处理单个发送任务
   * @param task 任务
   * @param worker_id Worker ID
   * @return MQ_SUCCESS, MQ_ERR_AUTH_PENDING, MQ_ERR_INFLIGHT_WINDOW,
   *         MQ_ERR_PACKET_DROPPED, or a terminal error
   */
  int process_send_task(WorkerSendTask& task, size_t worker_id);

  /**
   * @brief 同一客户端固定到同一Worker，保持发送顺序
   * @return Worker索引
   */
  size_t select_worker(const MQTTString& client_id) const;

  /**
   * @brief 停止Worker协程。在创建它们的线程上会唤醒、等待并回收；
   *        在其他线程上只放弃句柄，由归属线程收尾。
   */
  void shutdown_workers();

 private:
  size_t worker_count_;
  size_t max_queue_size_;
  std::atomic<bool> running_;
  std::atomic<bool> should_stop_;
  // 创建Worker协程的线程，只有该线程可以唤醒和回收它们
  std::thread::id owner_thread_;

  std::vector<std::unique_ptr<WorkerData>> workers_;

  // 统计信息
  std::atomic<size_t> total_submitted_{0};
  mutable CoroMutex stats_mutex_;  // 使用协程锁
  std::atomic<double> avg_processing_time_ms_{0.0};

  // 全局会话管理器引用（用于查找handler）
  ThreadLocalSessionManager* session_manager_;
};

}  // namespace mqtt

#endif  // MQTT_SEND_WORKER_POOL_H
