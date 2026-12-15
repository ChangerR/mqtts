#pragma once
#include <netinet/in.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "logger.h"
#include "mqtt_allocator.h"
#include "mqtt_auth_interface.h"
#include "mqtt_config.h"
#include "mqtt_define.h"
#include "mqtt_event_notifier.h"
#include "mqtt_parser.h"
#include "mqtt_runtime.h"
#include "mqtt_socket.h"

class MQTTServer;

struct ClientContext
{
  MQTTServer* server;  // Server instance pointer
  MQTTSocket* client;
  std::string client_id;
  std::string trace_id;
  std::string client_ip;
  int client_port;
  MQTTAllocator* allocator;  // Client-specific allocator

  // Run on the owning event thread, after the handler and socket are released.
  // The child is unregistered by the allocator id, not by ctx->client_id, so a
  // destroyed or moved-from context string cannot leave a registration behind.
  static void destroy(ClientContext* ctx)
  {
    if (!(MQ_ISNULL(ctx) || MQ_ISNULL(ctx->allocator))) {
      MQTTAllocator* allocator = ctx->allocator;
      MQTTAllocator* parent = allocator->get_parent();
      const std::string id = allocator->get_id();
      ctx->~ClientContext();
      allocator->deallocate(ctx, sizeof(ClientContext));
      if (parent) {
        parent->remove_child(id);
      }
    }
  }
};

struct PendingAccept
{
  int fd;
  struct sockaddr_in addr;
  socklen_t len;

  PendingAccept() : fd(-1), addr(), len(0) {}
};

// 跨线程交接已 accept 的 fd。入队持锁，唤醒在锁外，避免丢掉 eventfd 通知。
class AcceptMailbox
{
 public:
  AcceptMailbox();
  ~AcceptMailbox();

  int init();
  int push(const PendingAccept& item);
  // 替换 out。调用前 out 必须为空，否则里面的 fd 会回到队列里被再次接管。
  void take_all(std::vector<PendingAccept>& out);
  int wait(int timeout_ms);
  int notify();
  // 关闭残留 fd，返回关闭的个数，供属主线程归还连接计数。
  int close_all();

 private:
  AcceptMailbox(const AcceptMailbox&);
  AcceptMailbox& operator=(const AcceptMailbox&);

  std::mutex mutex_;
  std::vector<PendingAccept> items_;
  mqtt::runtime::EventNotifier notifier_;
};

class MQTTServer
{
 public:
  MQTTServer(const std::string& host, int port);
  MQTTServer(const mqtt::ServerConfig& config, const mqtt::MemoryConfig& memory_config,
             const mqtt::ProtocolLimits& protocol_limits);
  virtual ~MQTTServer();

  int start();
  void run();
  void stop();
  bool is_running() const { return running_; }
  void set_auth_manager(mqtt::auth::AuthManager* manager) { auth_manager_ = manager; }

  // 连接管理
  bool can_accept_connection() const;
  int add_connection();
  int remove_connection();
  int get_connection_count() const { return current_connections_.load(); }

 private:
  struct HandoffArgs
  {
    MQTTServer* server;
    uint32_t slot;

    HandoffArgs() : server(NULL), slot(0) {}
  };

  static void* accept_routine(void* arg);
  static void* handoff_routine(void* arg);
  static void* client_routine(void* arg);
  static void handle_client(ClientContext* ctx);

  // Event loop callback for pending message processing
  static int eventloop_callback(void* arg);

  void destroy_server_socket();
  // 调用方已经计入连接。失败时释放 socket / 上下文，由调用方归还计数。
  int spawn_client(MQTTSocket* client);
  // 仅 slot 0 调用。目标为 0 时在本线程构造 socket，否则交给该 slot 的邮箱。
  int dispatch_accepted(const PendingAccept& item);

 private:
  MQTTSocket* server_socket_;
  mutable bool running_;
  std::string host_;
  int port_;

  // 服务器配置
  mqtt::ServerConfig server_config_;
  mqtt::MemoryConfig memory_config_;
  mqtt::ProtocolLimits protocol_limits_;

  // 连接管理
  std::atomic<int> current_connections_;
  mqtt::auth::AuthManager* auth_manager_ = nullptr;

  // 只有 slot 0 接受连接。accept_seq_ 对活跃交接协程数取模，fd 经邮箱交给目标线程。
  // 目标线程才能创建 socket：root 分配器是线程局部的。
  std::vector<std::unique_ptr<AcceptMailbox>> mailboxes_;
  std::vector<HandoffArgs> handoff_args_;
  std::atomic<uint32_t> active_slots_{0};
  std::atomic<uint64_t> accept_seq_{0};
  std::atomic<uint32_t> accept_slot_next_{0};
};
