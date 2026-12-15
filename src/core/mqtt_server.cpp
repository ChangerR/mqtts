#include "mqtt_server.h"
#include <arpa/inet.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <new>
#include "logger.h"
#include "mqtt_allocator.h"
#include "mqtt_memory_tags.h"
#include "mqtt_protocol_handler.h"
#include "mqtt_session_manager_v2.h"
#include "mqtt_string_utils.h"
#include "websocket_handler_adapter.h"
#include "websocket_mqtt_bridge.h"
#include "websocket_protocol_handler.h"
using namespace mqtt;

namespace {
static const int kAcceptBatchMax = 64;
static const int kAcceptLimitBackoffMs = 100;
static const int kHandoffWaitMs = 100;

static std::string to_fixed_base62(uint64_t value, size_t width)
{
  static const char kAlphabet[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
  std::string encoded;
  do {
    encoded.push_back(kAlphabet[value % 62]);
    value /= 62;
  } while (value > 0);

  while (encoded.size() < width) {
    encoded.push_back('0');
  }

  if (encoded.size() > width) {
    encoded.resize(width);
  }
  std::reverse(encoded.begin(), encoded.end());
  return encoded;
}

static uint32_t encode_client_ip(const std::string& ip)
{
  uint32_t ret = 0;
  struct in_addr addr;
  if (inet_pton(AF_INET, ip.c_str(), &addr) == 1) {
    ret = ntohl(addr.s_addr);
  } else {
    ret = static_cast<uint32_t>(std::hash<std::string>{}(ip));
  }
  return ret;
}

// Client tasks belong to the thread that adopted them. A libco coroutine may
// only be reclaimed by that thread.
static std::vector<mqtt::runtime::TaskHandle>& thread_client_tasks()
{
  static thread_local std::vector<mqtt::runtime::TaskHandle> tasks;
  return tasks;
}

static size_t& finished_client_task_count()
{
  static thread_local size_t count = 0;
  return count;
}

static void note_client_task_finished()
{
  ++finished_client_task_count();
}

static void release_finished_client_tasks()
{
  if (finished_client_task_count() > 0) {
    std::vector<mqtt::runtime::TaskHandle>& tasks = thread_client_tasks();
    size_t kept = 0;
    for (size_t i = 0; i < tasks.size(); ++i) {
      if (tasks[i].is_finished()) {
        tasks[i].release();
      } else {
        if (kept != i) {
          tasks[kept] = std::move(tasks[i]);
        }
        ++kept;
      }
    }
    tasks.resize(kept);
    finished_client_task_count() = 0;
  }
}

static std::string make_client_allocator_id(const std::string& ip, int port)
{
  // Thread-local root allocators already isolate ids across event threads.
  // Keep the endpoint in the id for logs, and append a per-thread sequence so
  // a reused ephemeral port cannot collide with a child that is still alive.
  static thread_local uint64_t seq = 0;
  return "client_" + ip + "_" + std::to_string(port) + "_" + std::to_string(++seq);
}

static std::string generate_session_trace_id(const std::string& client_ip, int client_port)
{
  const uint64_t ts_us =
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count());
  const uint32_t ip_code = encode_client_ip(client_ip);
  const uint16_t port_code = static_cast<uint16_t>(client_port & 0xFFFF);
  const uint64_t endpoint_code = (static_cast<uint64_t>(ip_code) << 16) | port_code;  // 48 bits

  // Session trace id based on time + client endpoint.
  // Y + ts_us(10) + ip_port(9) => 20 chars
  return "Y-" + to_fixed_base62(ts_us, 10) + to_fixed_base62(endpoint_code, 9) + "-0";
}
}  // namespace

MQTTServer::MQTTServer(const std::string& host, int port)
    : server_socket_(NULL), running_(false), host_(host), port_(port), current_connections_(0)
{
  // 使用默认配置
  server_config_.bind_address = host;
  server_config_.port = static_cast<uint16_t>(port);
  server_config_.max_connections = 1000;
  server_config_.backlog = 128;
  protocol_limits_ = mqtt::ProtocolLimits::defaults();
}

MQTTServer::MQTTServer(const mqtt::ServerConfig& config, const mqtt::MemoryConfig& memory_config,
                       const mqtt::ProtocolLimits& protocol_limits)
    : server_socket_(NULL),
      running_(false),
      host_(config.bind_address),
      port_(config.port),
      server_config_(config),
      memory_config_(memory_config),
      protocol_limits_(protocol_limits),
      current_connections_(0)
{
}

MQTTServer::~MQTTServer()
{
  stop();
}

bool MQTTServer::can_accept_connection() const
{
  return current_connections_.load() < server_config_.max_connections;
}

int MQTTServer::add_connection()
{
  int ret = MQ_SUCCESS;

  if (current_connections_.load() >= server_config_.max_connections) {
    LOG_WARN("Cannot add connection: maximum connections ({}) reached",
             server_config_.max_connections);
    ret = MQ_ERR_CONNECT_SERVER_UNAVAILABLE;
  } else {
    current_connections_.fetch_add(1);
    LOG_DEBUG("新连接建立，当前连接数: {}/{}", current_connections_.load(),
              server_config_.max_connections);
  }

  return ret;
}

int MQTTServer::remove_connection()
{
  int ret = MQ_SUCCESS;

  if (current_connections_.load() <= 0) {
    LOG_WARN("Cannot remove connection: connection count is already 0");
    ret = MQ_ERR_INTERNAL;
  } else {
    current_connections_.fetch_sub(1);
    LOG_DEBUG("连接断开，当前连接数: {}/{}", current_connections_.load(),
              server_config_.max_connections);
  }

  return ret;
}

void MQTTServer::destroy_server_socket()
{
  if (MQ_NOT_NULL(server_socket_)) {
    server_socket_->close();
    MQTTAllocator* root = MQ_MEM_MANAGER.get_root_allocator();
    server_socket_->~MQTTSocket();
    if (MQ_NOT_NULL(root)) {
      root->deallocate(server_socket_, sizeof(MQTTSocket));
    }
    server_socket_ = NULL;
  }
}

int MQTTServer::start()
{
  int ret = MQ_SUCCESS;
  if (running_) {
    LOG_WARN("Server is already running");
  } else if (MQ_FAIL(MQTTSocket::create_tcp_socket(server_socket_))) {
    LOG_ERROR("Failed to create server socket for {}:{}", host_, port_);
    ret = MQ_ERR_SOCKET;
  } else if (MQ_FAIL(server_socket_->listen(host_.c_str(), port_, true, server_config_.backlog))) {
    LOG_ERROR("Failed to start listening on {}:{}", host_, port_);
    destroy_server_socket();
    ret = MQ_ERR_SOCKET;
  } else {
    int workers = server_config_.thread_count;
    if (workers < 1) {
      workers = 1;
    }
    mailboxes_.clear();
    handoff_args_.clear();
    mailboxes_.reserve(static_cast<size_t>(workers));
    handoff_args_.resize(static_cast<size_t>(workers));
    for (int i = 0; i < workers; ++i) {
      if (MQ_FAIL(ret)) {
        break;
      }
      AcceptMailbox* mailbox = new (std::nothrow) AcceptMailbox();
      if (MQ_ISNULL(mailbox)) {
        LOG_ERROR("Failed to allocate accept mailbox {}", i);
        ret = MQ_ERR_MEMORY_ALLOC;
      } else {
        std::unique_ptr<AcceptMailbox> owned(mailbox);
        if (MQ_FAIL(owned->init())) {
          LOG_ERROR("Failed to init accept mailbox {}", i);
        } else {
          mailboxes_.push_back(std::move(owned));
        }
      }
    }
    if (MQ_FAIL(ret)) {
      mailboxes_.clear();
      handoff_args_.clear();
      destroy_server_socket();
    } else {
      running_ = true;
      LOG_INFO("MQTT Server initialized on {}:{} (max_connections: {}, backlog: {})", host_, port_,
               server_config_.max_connections, server_config_.backlog);
    }
  }
  return ret;
}

void MQTTServer::run()
{
  mqtt::runtime::TaskHandle handoff_task;
  mqtt::runtime::TaskHandle accept_task;
  uint32_t slot = 0;
  bool have_slot = false;
  if (!running_) {
    LOG_WARN("Server is not running");
  } else {
    slot = accept_slot_next_.fetch_add(1, std::memory_order_relaxed);
    if (slot >= mailboxes_.size() || slot >= handoff_args_.size()) {
      LOG_ERROR("Accept slot {} has no mailbox ({})", slot, mailboxes_.size());
    } else {
      have_slot = true;
      handoff_args_[slot].server = this;
      handoff_args_[slot].slot = slot;
      handoff_task = mqtt::runtime::current_runtime().spawn(handoff_routine, &handoff_args_[slot]);
      if (!handoff_task.is_valid()) {
        LOG_ERROR("Failed to create handoff task for slot {}", slot);
      } else {
        active_slots_.fetch_add(1, std::memory_order_release);
        if (0 == slot) {
          accept_task = mqtt::runtime::current_runtime().spawn(accept_routine, this);
          if (!accept_task.is_valid()) {
            LOG_ERROR("Failed to create accept task");
          }
        }
      }
    }
    LOG_INFO("MQTT Server running on {}:{}", host_, port_);
    mqtt::runtime::current_runtime().run_event_loop(eventloop_callback, this);
    if (have_slot) {
      const int closed = mailboxes_[slot]->close_all();
      for (int i = 0; i < closed; ++i) {
        remove_connection();
      }
    }
    thread_client_tasks().clear();
  }
}

void MQTTServer::stop()
{
  if (running_) {
    LOG_INFO("Stopping MQTT Server on {}:{}", host_, port_);
    running_ = false;
    destroy_server_socket();
    LOG_INFO("MQTT Server stopped");
  }
}

AcceptMailbox::AcceptMailbox() {}

AcceptMailbox::~AcceptMailbox()
{
  (void)close_all();
}

int AcceptMailbox::init()
{
  int ret = MQ_SUCCESS;
  if (MQ_FAIL(notifier_.init())) {
    LOG_ERROR("Failed to init accept mailbox notifier");
  }
  return ret;
}

int AcceptMailbox::push(const PendingAccept& item)
{
  int ret = MQ_SUCCESS;
  try {
    std::lock_guard<std::mutex> guard(mutex_);
    items_.push_back(item);
  } catch (const std::bad_alloc&) {
    ret = MQ_ERR_MEMORY_ALLOC;
  }
  return ret;
}

void AcceptMailbox::take_all(std::vector<PendingAccept>& out)
{
  std::lock_guard<std::mutex> guard(mutex_);
  out.swap(items_);
}

int AcceptMailbox::wait(int timeout_ms)
{
  int ret = notifier_.wait(timeout_ms);
  return ret;
}

int AcceptMailbox::notify()
{
  int ret = notifier_.notify();
  return ret;
}

int AcceptMailbox::close_all()
{
  int closed = 0;
  std::vector<PendingAccept> leftover;
  take_all(leftover);
  for (size_t i = 0; i < leftover.size(); ++i) {
    if (leftover[i].fd >= 0) {
      ::close(leftover[i].fd);
      leftover[i].fd = -1;
      ++closed;
    }
  }
  return closed;
}

int MQTTServer::spawn_client(MQTTSocket* client)
{
  int ret = MQ_SUCCESS;
  MQTTAllocator* root = MQ_MEM_MANAGER.get_root_allocator();
  MQTTAllocator* client_allocator = NULL;
  ClientContext* ctx = NULL;
  std::string client_id;
  if (MQ_ISNULL(client)) {
    ret = MQ_ERR_INVALID_ARGS;
  } else if (MQ_ISNULL(root)) {
    LOG_ERROR("Failed to get root allocator");
    client->close();
    ret = MQ_ERR_SOCKET_ALLOC;
  } else {
    client_id = make_client_allocator_id(client->get_peer_addr(), client->get_peer_port());
    client_allocator = root->create_child(client_id.c_str(), MQTTMemoryTag::MEM_TAG_CLIENT,
                                          memory_config_.client_max_size);
    if (MQ_ISNULL(client_allocator)) {
      LOG_ERROR("Failed to create client allocator {}", client_id);
      client->~MQTTSocket();
      root->deallocate(client, sizeof(MQTTSocket));
      client = NULL;
      ret = MQ_ERR_MEMORY_ALLOC;
    }
  }

  if (MQ_SUCC(ret)) {
    void* ctx_mem = client_allocator->allocate(sizeof(ClientContext));
    if (MQ_ISNULL(ctx_mem)) {
      LOG_ERROR("Failed to allocate client context");
      root->remove_child(client_id);
      client->~MQTTSocket();
      root->deallocate(client, sizeof(MQTTSocket));
      client = NULL;
      ret = MQ_ERR_MEMORY_ALLOC;
    } else {
      ctx = new (ctx_mem) ClientContext();
      ctx->server = this;
      ctx->client = client;
      ctx->client_id = client_id;
      ctx->client_ip = client->get_peer_addr();
      ctx->client_port = client->get_peer_port();
      ctx->trace_id = generate_session_trace_id(ctx->client_ip, ctx->client_port);
      ctx->allocator = client_allocator;
    }
  }

  if (MQ_SUCC(ret)) {
    LOG_DEBUG("Accepted new connection from {}:{}", client->get_peer_addr(),
              client->get_peer_port());
    mqtt::runtime::TaskHandle client_task =
        mqtt::runtime::current_runtime().spawn(client_routine, ctx);
    if (!client_task.is_valid()) {
      LOG_ERROR("Failed to create client task for {}:{}", ctx->client_ip, ctx->client_port);
      client->close();
      client->~MQTTSocket();
      root->deallocate(client, sizeof(MQTTSocket));
      ClientContext::destroy(ctx);
      ret = MQ_ERR_INTERNAL;
    } else {
      thread_client_tasks().push_back(std::move(client_task));
      release_finished_client_tasks();
    }
  }
  return ret;
}

int MQTTServer::dispatch_accepted(const PendingAccept& item)
{
  int ret = MQ_SUCCESS;
  uint32_t slots = active_slots_.load(std::memory_order_acquire);
  uint32_t target = 0;
  if (0 == slots) {
    slots = 1;
  }
  target = static_cast<uint32_t>(accept_seq_.fetch_add(1, std::memory_order_relaxed) % slots);
  if (0 == target) {
    MQTTSocket* client = NULL;
    ret = MQTTSocket::adopt_accepted(item.fd, item.addr, item.len, client);
    if (MQ_SUCC(ret)) {
      ret = spawn_client(client);
    }
  } else if (target >= mailboxes_.size() || MQ_ISNULL(mailboxes_[target].get())) {
    ::close(item.fd);
    ret = MQ_ERR_INTERNAL;
  } else if (MQ_FAIL(mailboxes_[target]->push(item))) {
    ::close(item.fd);
  } else {
    // 通知失败时交接协程仍会在下一次 wait 超时后取走 fd。
    (void)mailboxes_[target]->notify();
  }
  return ret;
}

void* MQTTServer::handoff_routine(void* arg)
{
  HandoffArgs* args = (HandoffArgs*)arg;
  MQTTServer* server = NULL;
  AcceptMailbox* mailbox = NULL;
  std::vector<PendingAccept> batch;
  int closed = 0;
  if (MQ_ISNULL(args) || MQ_ISNULL(args->server) || args->slot >= args->server->mailboxes_.size()) {
    LOG_ERROR("Accept handoff started without a mailbox");
  } else {
    server = args->server;
    mailbox = server->mailboxes_[args->slot].get();
  }
  while (MQ_NOT_NULL(server) && server->running_ && MQ_NOT_NULL(mailbox)) {
    (void)mailbox->wait(kHandoffWaitMs);
    batch.clear();
    mailbox->take_all(batch);
    for (size_t i = 0; i < batch.size(); ++i) {
      int ret = MQ_SUCCESS;
      MQTTSocket* client = NULL;
      ret = MQTTSocket::adopt_accepted(batch[i].fd, batch[i].addr, batch[i].len, client);
      if (MQ_SUCC(ret)) {
        ret = server->spawn_client(client);
      }
      if (MQ_FAIL(ret)) {
        server->remove_connection();
      }
    }
    batch.clear();
  }
  if (MQ_NOT_NULL(mailbox) && MQ_NOT_NULL(server)) {
    closed = mailbox->close_all();
    for (int i = 0; i < closed; ++i) {
      server->remove_connection();
    }
  }
  return NULL;
}

void* MQTTServer::accept_routine(void* arg)
{
  MQTTServer* server = (MQTTServer*)arg;
  int ret = MQ_SUCCESS;
  if (MQ_ISNULL(server) || MQ_ISNULL(server->server_socket_)) {
    LOG_ERROR("Server socket is NULL");
    ret = MQ_ERR_SOCKET;
  } else {
    LOG_INFO("Accept routine started, running: {}", server->running_);
  }

  // seq % active_slots_ 在每个 slot 的交接协程进入 wait 之后才指向活线程。
  while (MQ_SUCC(ret) && server->running_ &&
         server->active_slots_.load(std::memory_order_acquire) <
             static_cast<uint32_t>(server->mailboxes_.size())) {
    mqtt::runtime::current_runtime().wait(-1, 0, 1);
  }

  while (MQ_SUCC(ret) && server->running_) {
    if (MQ_ISNULL(server->server_socket_)) {
      ret = MQ_ERR_SOCKET;
    } else if (!server->can_accept_connection()) {
      const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
      static std::atomic<int64_t> last_warn_ms(0);
      int64_t previous_ms = last_warn_ms.load(std::memory_order_relaxed);
      if (now_ms - previous_ms >= 1000 &&
          last_warn_ms.compare_exchange_strong(previous_ms, now_ms, std::memory_order_relaxed)) {
        LOG_WARN("达到最大连接数限制 ({}), 等待连接释放", server->server_config_.max_connections);
      }
      // 监听 fd 上已有完成的握手时，等它可读会立刻返回并空转。
      mqtt::runtime::current_runtime().wait(-1, 0, kAcceptLimitBackoffMs);
    } else {
      mqtt::runtime::current_runtime().wait_readable(server->server_socket_->get_fd(), 1000);
      if (MQ_ISNULL(server->server_socket_) || !server->server_socket_->is_connected()) {
        LOG_WARN("Server socket disconnected");
        ret = MQ_ERR_SOCKET;
      } else {
        for (int n = 0; n < kAcceptBatchMax; ++n) {
          int fd = -1;
          struct sockaddr_in addr;
          socklen_t len = 0;
          PendingAccept item;
          if (MQ_FAIL(ret)) {
            break;
          } else if (MQ_FAIL(server->server_socket_->accept_raw(fd, addr, len))) {
            if (ret == MQ_ERR_SOCKET_ACCEPT_WOULDBLOCK) {
              ret = MQ_SUCCESS;
              break;
            }
            LOG_ERROR("Failed to accept connection");
            if (MQ_ISNULL(server->server_socket_) || !server->server_socket_->is_connected()) {
              ret = MQ_ERR_SOCKET;
            } else {
              ret = MQ_SUCCESS;
              mqtt::runtime::current_runtime().wait(-1, 0, kAcceptLimitBackoffMs);
              break;
            }
          } else if (MQ_FAIL(server->add_connection())) {
            ::close(fd);
            ret = MQ_SUCCESS;
          } else {
            item.fd = fd;
            item.addr = addr;
            item.len = len;
            if (MQ_FAIL(server->dispatch_accepted(item))) {
              server->remove_connection();
              ret = MQ_SUCCESS;
            }
          }
        }
      }
    }
  }
  return NULL;
}

void* MQTTServer::client_routine(void* arg)
{
  ClientContext* ctx = (ClientContext*)arg;
  MQTTSocket* client = ctx->client;
  const std::string session_trace_id = ctx->trace_id;
  mqtt_log_ctx::bind_trace_id(session_trace_id);
  struct TraceCleanupGuard
  {
    ~TraceCleanupGuard() { mqtt_log_ctx::clear_trace_id(); }
  } trace_cleanup_guard;

  // Handle client connection
  handle_client(ctx);

  // Cleanup. 排空最多 kGracefulDrainMs，这段时间连接计数仍占用。
  if (MQ_NOT_NULL(client)) {
    if (client->graceful_close_pending()) {
      (void)client->drain_and_close(MQTTSocket::kGracefulDrainMs, MQTTSocket::kGracefulDrainBytes);
    } else {
      client->close();
    }
    client->~MQTTSocket();  // Call destructor explicitly
    MQTTAllocator* root = MQ_MEM_MANAGER.get_root_allocator();
    root->deallocate(client, sizeof(MQTTSocket));
  }

  // 减少连接计数
  ctx->server->remove_connection();

  ClientContext::destroy(ctx);

  note_client_task_finished();
  return NULL;
}

void MQTTServer::handle_client(ClientContext* ctx)
{
  int ret = MQ_SUCCESS;

  const auto established = std::chrono::steady_clock::now();
  const uint32_t connect_budget = ctx->server->protocol_limits_.connect_timeout_seconds;
  int peek_ms = 1000;
  if (connect_budget == 0) {
    peek_ms = 0;
  } else {
    const uint64_t budget_ms = static_cast<uint64_t>(connect_budget) * 1000;
    if (budget_ms < static_cast<uint64_t>(peek_ms)) {
      peek_ms = static_cast<int>(budget_ms);
    }
  }

  // Detect if this is a WebSocket connection. 探测时间算进 CONNECT 超时。
  bool is_websocket = ctx->client->is_websocket_upgrade_request(peek_ms);

  if (is_websocket) {
    LOG_INFO("Detected WebSocket upgrade request from {}:{}", ctx->client_ip, ctx->client_port);

    // Create WebSocket protocol handler
    websocket::WebSocketProtocolHandler* ws_handler =
        new (ctx->allocator->allocate(sizeof(websocket::WebSocketProtocolHandler)))
            websocket::WebSocketProtocolHandler(ctx->allocator);

    // Create WebSocket-MQTT bridge
    websocket::WebSocketMQTTBridge* bridge =
        new (ctx->allocator->allocate(sizeof(websocket::WebSocketMQTTBridge)))
            websocket::WebSocketMQTTBridge(ctx->allocator, websocket::MessageFormat::JSON);
    bridge->set_protocol_limits(&ctx->server->protocol_limits_);
    bridge->set_auth_manager(ctx->server->auth_manager_);

    // Create adapter to bridge WebSocket and MQTT protocol handlers
    websocket::WebSocketHandlerAdapter* adapter =
        new (ctx->allocator->allocate(sizeof(websocket::WebSocketHandlerAdapter)))
            websocket::WebSocketHandlerAdapter(ctx->allocator, bridge, ws_handler, ctx->client_id);
    adapter->set_protocol_limits(&ctx->server->protocol_limits_);

    // Initialize bridge with session manager
    mqtt::GlobalSessionManager& session_manager = mqtt::GlobalSessionManagerInstance::instance();
    adapter->set_session_manager(&session_manager);
    if (MQ_SUCC(bridge->init(&session_manager))) {
      // Initialize WebSocket handler
      if (MQ_SUCC(ws_handler->init(ctx->client, ctx->client_ip, ctx->client_port))) {
        // Set the client ID for WebSocket handler
        ws_handler->set_client_id(ctx->client_id);

        // Register handler with bridge
        bridge->register_handler(ctx->client_id, ws_handler);
        bridge->bind_session_handler(ctx->client_id, adapter);
        ws_handler->set_connection_established(established);

        // Set bridge reference in handler
        ws_handler->set_bridge(bridge);

        // Register the adapter with the session manager for message forwarding
        mqtt::MQTTString client_id_mqtt = mqtt::to_mqtt_string(ctx->client_id, ctx->allocator);
        if (MQ_SUCC(session_manager.register_session(client_id_mqtt, adapter))) {
          LOG_INFO("WebSocket handler adapter registered for client {}", ctx->client_id);

          // Process WebSocket connection
          try {
            ret = ws_handler->process();
          } catch (const std::bad_alloc&) {
            LOG_WARN("WebSocket client {}:{} exceeded its memory budget, closing", ctx->client_ip,
                     ctx->client_port);
            ctx->client->close();
            ret = MQ_ERR_MEMORY_ALLOC;
          }
          if (ret != 0) {
            if (MQ_IS_ERR_SOCKET(ret)) {
              LOG_DEBUG("WebSocket client {}:{} disconnected with error: {}", ctx->client_ip,
                        ctx->client_port, ret);
            } else {
              LOG_WARN("WebSocket client {}:{} disconnected with error: {}", ctx->client_ip,
                       ctx->client_port, ret);
            }
          }

        } else {
          LOG_ERROR("Failed to register WebSocket adapter with session manager");
        }

        // Unregister handler from bridge
        bridge->unregister_handler(ctx->client_id);
      } else {
        LOG_ERROR("Failed to initialize WebSocket handler");
      }
    } else {
      LOG_ERROR("Failed to initialize WebSocket-MQTT bridge");
    }

    // Cleanup
    adapter->~WebSocketHandlerAdapter();
    ctx->allocator->deallocate(adapter, sizeof(websocket::WebSocketHandlerAdapter));

    ws_handler->~WebSocketProtocolHandler();
    ctx->allocator->deallocate(ws_handler, sizeof(websocket::WebSocketProtocolHandler));

    bridge->~WebSocketMQTTBridge();
    ctx->allocator->deallocate(bridge, sizeof(websocket::WebSocketMQTTBridge));

  } else {
    // Regular MQTT connection
    LOG_DEBUG("Regular MQTT connection from {}:{}", ctx->client_ip, ctx->client_port);

    // Create protocol handler
    MQTTProtocolHandler* handler = new (ctx->allocator->allocate(sizeof(MQTTProtocolHandler)))
        MQTTProtocolHandler(ctx->allocator);
    handler->set_protocol_limits(&ctx->server->protocol_limits_);
    handler->set_auth_manager(ctx->server->auth_manager_);

    // Initialize handler
    if (MQ_FAIL(handler->init(ctx->client, ctx->client_ip, ctx->client_port))) {
      LOG_WARN("failed to init handler, error: {}", ret);
    } else {
      // Set session manager reference
      mqtt::GlobalSessionManager& session_manager = mqtt::GlobalSessionManagerInstance::instance();
      handler->set_session_manager(&session_manager);
      handler->set_connection_established(established);

      // Process packets until client disconnects
      try {
        ret = handler->process();
      } catch (const std::bad_alloc&) {
        LOG_WARN("Client {}:{} exceeded its memory budget, closing", ctx->client_ip,
                 ctx->client_port);
        ctx->client->close();
        ret = MQ_ERR_MEMORY_ALLOC;
      }
      if (ret != 0) {
        if (MQ_IS_ERR_SOCKET(ret)) {
          LOG_DEBUG("Client {}:{} disconnected with error: {}", ctx->client_ip, ctx->client_port,
                    ret);
        } else {
          LOG_WARN("Client {}:{} disconnected with error: {}", ctx->client_ip, ctx->client_port,
                   ret);
        }
      }
    }

    // 读缓冲里的未解析字节已经离开套接字。排空只 recv 得到后面的字节，两边都要计入。
    if (MQ_NOT_NULL(ctx->client) && ctx->client->graceful_close_pending()) {
      ctx->client->account_buffered_unread(handler->unread_buffered_bytes());
    }

    // Cleanup
    handler->~MQTTProtocolHandler();
    ctx->allocator->deallocate(handler, sizeof(MQTTProtocolHandler));
  }
}

int MQTTServer::eventloop_callback(void* arg)
{
  MQTTServer* server = (MQTTServer*)arg;

  release_finished_client_tasks();

  mqtt::GlobalSessionManager& session_manager = mqtt::GlobalSessionManagerInstance::instance();

  // Get current thread's session manager
  mqtt::ThreadLocalSessionManager* local_manager = session_manager.get_thread_manager();
  if (local_manager) {
    if (server->running_) {
      if (local_manager->dispatcher_running()) {
        // 兜底写 eventfd。同线程入队只 signal 条件变量，pfn 里再 signal 要等下一次 epoll。
        // worker 满时 dispatch_blocked_ 为真，再写会和桥接协程读空 armed_ 空转。
        if (local_manager->has_inbox_work() && !local_manager->dispatch_blocked()) {
          local_manager->wake_dispatcher_from_eventloop();
        }
      } else {
        int processed = local_manager->process_pending_messages_nowait(kEventLoopPendingDrainBatch);
        if (processed > 0) {
          LOG_DEBUG("Processed {} pending messages in eventloop callback", processed);
        }
        local_manager->process_control_messages();
      }
      local_manager->flush_queue_full_reports();
    }
    // 停机时尽力发布尚未到期的遗嘱，不保证一定赶上进程退出。
    session_manager.process_due_wills(server->auth_manager_, !server->running_);
  }

  return 0;  // Continue eventloop
}
