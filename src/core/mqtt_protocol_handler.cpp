#include "mqtt_protocol_handler.h"
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <chrono>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include "logger.h"
#include "mqtt_allocator.h"
#include "mqtt_connack_limits.h"
#include "mqtt_connection_watch.h"
#include "mqtt_coroutine_utils.h"
#include "mqtt_memory_tags.h"
#include "mqtt_parser.h"
#include "mqtt_runtime.h"
#include "mqtt_session_manager_v2.h"
#include "mqtt_socket.h"
namespace mqtt {

static const size_t kInitialReadBufferSize = 4096;
static const size_t kReadBufferKeepSize = 16384;
static const size_t kMaxRecvChunk = 65536;
static const size_t kReadCompactTailBytes = 512;

namespace {
static bool is_supported_protocol_name_version(const MQTTString& protocol_name,
                                               uint8_t protocol_version)
{
  bool ret = false;
  const std::string name = from_mqtt_string(protocol_name);
  if (protocol_version == 3) {
    ret = name == "MQIsdp";
  } else if (protocol_version == 4 || protocol_version == 5) {
    ret = name == "MQTT";
  } else {
    ret = false;
  }
  return ret;
}
void yield_inbound_read(MQTTSocket* socket)
{
  if (socket && socket->is_connected()) {
    (void)mqtt::runtime::current_runtime().wait(socket->get_fd(), POLLIN | POLLOUT, 1);
  }
}
}  // namespace

int frame_packet(const uint8_t* data, size_t len, size_t limit, size_t& packet_size,
                 size_t& header_size, uint32_t& remaining_length)
{
  int ret = MQ_SUCCESS;
  packet_size = 0;
  header_size = 0;
  remaining_length = 0;

  if (len == 0 || data == NULL) {
    ret = MQ_SUCCESS;
  } else {
    size_t index = 1;
    uint32_t value = 0;
    uint32_t multiplier = 1;
    bool decoded = false;
    size_t length_bytes = 0;
    while (index < len && length_bytes < 4 && !decoded && MQ_SUCC(ret)) {
      const uint8_t byte = data[index];
      ++index;
      ++length_bytes;
      value += static_cast<uint32_t>(byte & 0x7F) * multiplier;
      if ((byte & 0x80) == 0) {
        decoded = true;
      } else if (length_bytes >= 4) {
        ret = MQ_ERR_PACKET_INVALID;
      } else {
        multiplier <<= 7;
      }
    }
    if (MQ_SUCC(ret) && decoded) {
      header_size = 1 + length_bytes;
      remaining_length = value;
      if (remaining_length > limit || header_size > limit ||
          header_size > limit - remaining_length) {
        ret = MQ_ERR_PACKET_TOO_LARGE;
      } else if (len >= header_size + remaining_length) {
        packet_size = header_size + remaining_length;
      }
    }
  }
  return ret;
}

MQTTProtocolHandler::MQTTProtocolHandler(MQTTAllocator* allocator)
    : buffer_(nullptr),
      current_buffer_size_(0),
      read_begin_(0),
      read_end_(0),
      packet_type_(0),
      remaining_length_(0),
      header_size_(0),
      socket_(nullptr),
      client_ip_(MQTTStrAllocator(allocator)),
      client_port_(0),
      client_id_(MQTTStrAllocator(allocator)),
      connected_(false),
      subscriptions_(MQTTSTLAllocator<LocalSubscription>(allocator)),
      allocator_(allocator),
      inbound_aliases_(allocator),
      will_topic_(MQTTStrAllocator(allocator)),
      will_payload_(MQTTSTLAllocator<uint8_t>(allocator)),
      parser_(nullptr),
      session_expiry_interval_(0),
      receive_maximum_(65535),
      maximum_packet_size_(268435455),
      topic_alias_maximum_(0),
      request_response_information_(false),
      request_problem_information_(true),
      negotiated_protocol_version_(5),
      version_negotiated_(false),
      allow_mqtt3x_(true),
      serialize_buffer_(nullptr),
      qos0_header_(nullptr),
      write_lock_acquired_(false),
      write_lock_condition_(),
      session_manager_(nullptr),
      queue_budget_(),
      auth_manager_(nullptr),
      current_user_info_(nullptr),
      current_auth_context_(nullptr),
      protocol_limits_(nullptr),
      client_keep_alive_(0),
      client_requested_session_expiry_(false)
{
  buffer_ = (char*)allocator_->allocate(kInitialReadBufferSize);
  if (!buffer_) {
    LOG_ERROR("Failed to allocate initial buffer");
  } else {
    current_buffer_size_ = kInitialReadBufferSize;

    parser_ = new (allocator_->allocate(sizeof(MQTTParser))) MQTTParser(allocator_);
    if (parser_) {
      parser_->set_protocol_version_hint(5);
    }

    serialize_buffer_ = new (allocator_->allocate(sizeof(MQTTBuffer))) MQTTBuffer(allocator_);
    qos0_header_ = new (allocator_->allocate(sizeof(MQTTBuffer))) MQTTBuffer(allocator_);
  }
}

void MQTTProtocolHandler::note_queue_stall(void* arg)
{
  SessionQueueBudget* budget = static_cast<SessionQueueBudget*>(arg);
  if (budget != NULL) {
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
    int64_t started = budget->stall_started_ms.load(std::memory_order_acquire);
    if (started == 0) {
      budget->stall_started_ms.compare_exchange_strong(started, now_ms, std::memory_order_release,
                                                       std::memory_order_relaxed);
    }
    // 等待期间只靠 send_blocked 和 20ms 宽限期。这里不写 last_stall_ms：瞬时 EAGAIN
    // 一旦先清 send_blocked 再清时间戳，发布线程会把健康订阅者当成慢消费者并灌满配额。
    budget->send_blocked.store(1, std::memory_order_release);
  }
}

void MQTTProtocolHandler::finish_queue_send(int result, bool blocked)
{
  if (queue_budget_) {
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
    const int64_t started = queue_budget_->stall_started_ms.load(std::memory_order_acquire);
    const bool sustained = started != 0 && (now_ms - started) >= kTransientStallGraceMs;
    // 先改 last_stall_ms，再清 send_blocked。反过来会留下一个窗口：send_blocked 已是 0，
    // 时间戳还在，budget_is_stalled 走 100ms 分支，快订阅者的背压被关掉。
    if (result == 0) {
      // 字节已经进内核缓冲。等待过程中的 stall 到此为止，健康订阅者恢复背压。
      int64_t last = queue_budget_->last_stall_ms.load(std::memory_order_acquire);
      if (last != 0) {
        queue_budget_->last_stall_ms.compare_exchange_strong(
            last, static_cast<int64_t>(0), std::memory_order_release, std::memory_order_relaxed);
      }
    } else if (blocked && sustained) {
      queue_budget_->last_stall_ms.store(now_ms, std::memory_order_release);
    } else if (blocked) {
      // 瞬时 EAGAIN 已经返回。不要留下 100ms 窗口，否则快订阅者会被当成慢消费者。
      int64_t last = queue_budget_->last_stall_ms.load(std::memory_order_acquire);
      if (last != 0) {
        queue_budget_->last_stall_ms.compare_exchange_strong(
            last, static_cast<int64_t>(0), std::memory_order_release, std::memory_order_relaxed);
      }
    }
    queue_budget_->send_blocked.store(0, std::memory_order_release);
    queue_budget_->stall_started_ms.store(0, std::memory_order_release);
  }
}

MQTTProtocolHandler::~MQTTProtocolHandler()
{
  if (queue_budget_) {
    queue_budget_->send_blocked.store(0, std::memory_order_release);
    queue_budget_->stall_started_ms.store(0, std::memory_order_release);
  }
  if (socket_) {
    socket_->set_send_block_hook(NULL, NULL);
  }
  // Final cleanup - unregister from session manager if still connected (failsafe)
  cleanup_session_registration("in destructor");

  if (buffer_) {
    allocator_->deallocate(buffer_, current_buffer_size_);
  }
  if (parser_) {
    parser_->~MQTTParser();
    allocator_->deallocate(parser_, sizeof(MQTTParser));
  }
  if (serialize_buffer_) {
    serialize_buffer_->~MQTTBuffer();
    allocator_->deallocate(serialize_buffer_, sizeof(MQTTBuffer));
  }
  if (qos0_header_) {
    qos0_header_->~MQTTBuffer();
    allocator_->deallocate(qos0_header_, sizeof(MQTTBuffer));
  }
  if (current_user_info_) {
    current_user_info_->~UserInfo();
    allocator_->deallocate(current_user_info_, sizeof(auth::UserInfo));
  }
  if (current_auth_context_) {
    current_auth_context_->~ClientAuthContext();
    allocator_->deallocate(current_auth_context_, sizeof(auth::ClientAuthContext));
  }
  release_will_properties();
}

size_t MQTTProtocolHandler::unread_buffered_bytes() const
{
  size_t ret = 0;
  if (MQ_NOT_NULL(buffer_) && read_end_ >= read_begin_) {
    ret = read_end_ - read_begin_;
  }
  return ret;
}

int MQTTProtocolHandler::init(MQTTSocket* socket, const std::string& client_ip, int client_port)
{
  int ret = MQ_SUCCESS;

  if (MQ_ISNULL(socket)) {
    LOG_ERROR("Socket cannot be null");
    ret = MQ_ERR_PARAM_V2;
  } else if (client_ip.empty()) {
    LOG_ERROR("Client IP cannot be empty");
    ret = MQ_ERR_PARAM_V2;
  } else if (client_port <= 0 || client_port > 65535) {
    LOG_ERROR("Client port {} is invalid", client_port);
    ret = MQ_ERR_PARAM_V2;
  } else {
    try {
      socket_ = socket;
      client_ip_ = to_mqtt_string(client_ip, allocator_);
      client_port_ = client_port;
      read_begin_ = 0;
      read_end_ = 0;
    } catch (const std::exception& e) {
      LOG_ERROR("Failed to initialize protocol handler: {}", e.what());
      ret = MQ_ERR_INTERNAL;
    }
  }

  return ret;
}

void MQTTProtocolHandler::arm_connection_watch()
{
  if (!(watch_.started())) {
    const auto established = established_set_ ? established_ : ConnectionWatch::now();
    watch_.start(established, effective_limits().connect_timeout_seconds);
  }
}

void MQTTProtocolHandler::signal_takeover_done()
{
  if (takeover_gate_) {
    takeover_gate_->done.store(true, std::memory_order_release);
    takeover_gate_.reset();
  }
}

void MQTTProtocolHandler::request_session_takeover(const std::shared_ptr<SessionTakeoverGate>& gate)
{
  if (gate && gate->phase.load(std::memory_order_acquire) == 2) {
    gate->done.store(true, std::memory_order_release);
  } else {
    takeover_gate_ = gate;
    takeover_pending_.store(true, std::memory_order_release);
    if (cleanup_finished_) {
      signal_takeover_done();
    } else {
      if (socket_ && socket_->get_fd() >= 0) {
        ::shutdown(socket_->get_fd(), SHUT_RD);
      }
    }
  }
}

int MQTTProtocolHandler::fail_protocol(ReasonCode reason, int err)
{
  int ret = MQ_SUCCESS;
  // MQTT-3.14.0-1: no DISCONNECT before a successful CONNACK, so a fault during CONNECT just
  // closes.
  if (connected_ && version_negotiated_ && negotiated_protocol_version_ >= 5 && socket_ &&
      socket_->is_connected()) {
    if (MQ_SUCC(send_disconnect(reason))) {
      (void)socket_->shutdown_write();
    }
  }
  if (session_manager_ && !protocol_fault_noted_) {
    session_manager_->note_malformed_disconnect();
    protocol_fault_noted_ = true;
  }
  LOG_WARN("Closing client {}:{} for protocol fault 0x{:02x}", client_ip_.c_str(), client_port_,
           static_cast<uint8_t>(reason));
  ret = err;
  return ret;
}

int MQTTProtocolHandler::process_loop()
{
  int ret = MQ_SUCCESS;
  int packets_since_yield = 0;
  while (MQ_SUCC(ret)) {
    if (takeover_pending_.load(std::memory_order_acquire)) {
      ret = MQ_ERR_SESSION;
      break;
    }
    // 旧 read_packet 每个包都先看套接字。同一段数据里 DISCONNECT 后面的包不能再解析。
    if (!socket_ || !socket_->is_connected()) {
      if (disconnect_received_) {
        LOG_DEBUG("Client {}:{} disconnected", client_ip_.c_str(), client_port_);
        LOG_DEBUG("Failed to read packet from client {}:{}, error: {}", client_ip_.c_str(),
                  client_port_, mqtt_error_string(MQ_ERR_SOCKET));
      } else {
        LOG_INFO("Client {}:{} disconnected", client_ip_.c_str(), client_port_);
        LOG_INFO("Failed to read packet from client {}:{}, error: {}", client_ip_.c_str(),
                 client_port_, mqtt_error_string(MQ_ERR_SOCKET));
      }
      ret = MQ_ERR_SOCKET;
      break;
    }

    size_t packet_size = 0;
    size_t framed_header = 0;
    uint32_t framed_remaining = 0;
    const size_t available = read_end_ - read_begin_;
    ret = frame_packet(reinterpret_cast<const uint8_t*>(buffer_ + read_begin_), available,
                       inbound_packet_limit(), packet_size, framed_header, framed_remaining);
    if (ret != MQ_SUCCESS) {
      // 同一轮已经入队、尚未让出的投递要先交给发送协程，再关连接。
      if (packets_since_yield > 0) {
        yield_inbound_read(socket_);
      }
      if (ret == MQ_ERR_PACKET_TOO_LARGE) {
        LOG_ERROR("Packet too large from client {}:{} (size: {}, max: {})", client_ip_.c_str(),
                  client_port_, framed_header + static_cast<size_t>(framed_remaining),
                  static_cast<size_t>(inbound_packet_limit()));
        ret = close_for_flow(ReasonCode::PacketTooLarge, ret);
      } else if (ret == MQ_ERR_PACKET_INVALID) {
        LOG_ERROR("Invalid remaining length from client {}:{}", client_ip_.c_str(), client_port_);
        ret = fail_protocol(ReasonCode::MalformedPacket, ret);
      } else {
        LOG_ERROR("Failed to read packet from client {}:{}, error: {}", client_ip_.c_str(),
                  client_port_, mqtt_error_string(ret));
      }
      break;
    } else if (packet_size == 0) {
      const size_t needed = framed_header > 0 ? framed_header + framed_remaining : available + 1;
      ret = prepare_read_space(needed);
      if (ret == MQ_SUCCESS) {
        ret = fill_read_buffer();
        if (takeover_pending_.load(std::memory_order_acquire)) {
          ret = MQ_ERR_SESSION;
        } else if (ret == MQ_ERR_SOCKET_TIMEOUT) {
          if (!watch_.connect_complete()) {
            if (session_manager_) {
              session_manager_->note_connect_timeout();
            }
            LOG_INFO("CONNECT timeout, closing client {}:{} without a response", client_ip_.c_str(),
                     client_port_);
          } else {
            if (session_manager_) {
              session_manager_->note_keepalive_timeout();
            }
            LOG_INFO("Keep alive timeout for client {}:{}", client_ip_.c_str(), client_port_);
            if (negotiated_protocol_version_ >= 5 && socket_ && socket_->is_connected()) {
              (void)send_disconnect(ReasonCode::KeepAliveTimeout);
            }
          }
        } else if (ret == MQ_ERR_PACKET_TOO_LARGE) {
          ret = close_for_flow(ReasonCode::PacketTooLarge, ret);
        } else if (ret == MQ_ERR_PACKET_INVALID) {
          ret = fail_protocol(ReasonCode::MalformedPacket, ret);
        } else if (ret == MQ_ERR_PACKET_TYPE || ret == MQ_ERR_PROTOCOL) {
          ret = fail_protocol(ReasonCode::ProtocolError, ret);
        } else if (ret != MQ_SUCCESS) {
          // MQ_IS_ERR_SOCKET 只覆盖 -3..-1，对端 RST 返回的是 MQ_ERR_SOCKET_RECV(-8)。
          const bool socket_error = ret <= MQ_ERR_SOCKET && ret >= MQ_ERR_SOCKET_TIMEOUT;
          if (socket_error && disconnect_received_) {
            LOG_DEBUG("Failed to read packet from client {}:{}, error: {}", client_ip_.c_str(),
                      client_port_, mqtt_error_string(ret));
          } else if (socket_error) {
            LOG_INFO("Failed to read packet from client {}:{}, error: {}", client_ip_.c_str(),
                     client_port_, mqtt_error_string(ret));
          } else {
            LOG_ERROR("Failed to read packet from client {}:{}, error: {}", client_ip_.c_str(),
                      client_port_, mqtt_error_string(ret));
          }
        }
      }
      if (ret != MQ_SUCCESS) {
        break;
      }
      continue;
    } else {
      header_size_ = framed_header;
      remaining_length_ = framed_remaining;
      ret = parse_packet(packet_size);
      if (ret == MQ_ERR_PACKET_INVALID) {
        if (packets_since_yield > 0) {
          yield_inbound_read(socket_);
        }
        ret = fail_protocol(ReasonCode::MalformedPacket, ret);
        break;
      }
      if (ret == MQ_ERR_PACKET_TYPE || ret == MQ_ERR_PROTOCOL ||
          ret == MQ_ERR_SESSION_NOT_CONNECTED) {
        if (packets_since_yield > 0) {
          yield_inbound_read(socket_);
        }
        ret = fail_protocol(ReasonCode::ProtocolError, MQ_ERR_PROTOCOL);
        break;
      }
      if (ret == MQ_ERR_TIMEOUT_V2 || ret == MQ_ERR_FLOW_CLOSED || ret == MQ_ERR_PACKET_TOO_LARGE ||
          ret == MQ_ERR_MEMORY_ALLOC) {
        break;
      }
      if (ret != 0) {
        break;
      }
      // recv 只在 EAGAIN 时让出。缓冲里还能拆包时不能只等 POLLIN，否则没有新数据会空等 1 ms。
      // 套接字通常可写，带上 POLLOUT 让下一轮 epoll 马上返回；发送协程用的是复制出来的 fd。
      if (++packets_since_yield >= kProcessLoopYieldEveryPackets) {
        packets_since_yield = 0;
        yield_inbound_read(socket_);
      }
    }
  }

  return ret;
}

int MQTTProtocolHandler::process()
{
  int ret = MQ_SUCCESS;
  arm_connection_watch();

  try {
    ret = process_loop();
  } catch (const std::bad_alloc&) {
    ret = MQ_ERR_MEMORY_ALLOC;
  }
  if (ret == MQ_ERR_MEMORY_ALLOC) {
    ret = close_for_memory_budget();
  }

  if (ret == MQ_ERR_SESSION && takeover_pending_.load(std::memory_order_acquire)) {
    if (negotiated_protocol_version_ >= 5 && socket_ && socket_->is_connected()) {
      (void)send_disconnect(ReasonCode::SessionTakenOver);
    }
    if (session_manager_) {
      session_manager_->note_session_takeover();
    }
    LOG_INFO("Session {} taken over, closing client {}:{}", from_mqtt_string(client_id_),
             client_ip_.c_str(), client_port_);
  }

  // Cleanup session registration when process() exits (for any reason: socket disconnect, error,
  // etc.)
  cleanup_session_registration("on process exit");

  return ret;
}

int MQTTProtocolHandler::prepare_read_space(size_t needed)
{
  int ret = MQ_SUCCESS;
  const size_t limit = inbound_packet_limit();
  if (needed > limit) {
    LOG_ERROR("Packet exceeds {} byte limit from client {}:{}", limit, client_ip_.c_str(),
              client_port_);
    ret = MQ_ERR_PACKET_TOO_LARGE;
  } else {
    const size_t tail_free = current_buffer_size_ - read_end_;
    if (read_begin_ > 0 &&
        (read_begin_ + needed > current_buffer_size_ || tail_free < kReadCompactTailBytes)) {
      const size_t unread = read_end_ - read_begin_;
      if (unread > 0) {
        memmove(buffer_, buffer_ + read_begin_, unread);
      }
      read_begin_ = 0;
      read_end_ = unread;
    }
    if (MQ_SUCC(ret) && needed > current_buffer_size_) {
      const size_t capped = std::max(limit, current_buffer_size_);
      const size_t new_size = std::max(needed, std::min(current_buffer_size_ * 2, capped));
      char* new_buffer = static_cast<char*>(allocator_->allocate(new_size));
      if (!new_buffer) {
        LOG_ERROR("Failed to resize buffer for client {}:{} (new size: {})", client_ip_.c_str(),
                  client_port_, new_size);
        ret = MQ_ERR_MEMORY_ALLOC;
      } else {
        if (read_end_ > 0) {
          memcpy(new_buffer, buffer_, read_end_);
        }
        allocator_->deallocate(buffer_, current_buffer_size_);
        buffer_ = new_buffer;
        current_buffer_size_ = new_size;
        LOG_DEBUG("Buffer resized to {} bytes for client {}:{}", new_size, client_ip_.c_str(),
                  client_port_);
      }
    }
  }
  return ret;
}

void MQTTProtocolHandler::release_grown_read_buffer()
{
  const size_t unread = read_end_ - read_begin_;
  if (current_buffer_size_ > kReadBufferKeepSize && unread <= kInitialReadBufferSize) {
    char* fresh = static_cast<char*>(allocator_->allocate(kInitialReadBufferSize));
    if (fresh) {
      if (unread > 0) {
        memcpy(fresh, buffer_ + read_begin_, unread);
      }
      allocator_->deallocate(buffer_, current_buffer_size_);
      buffer_ = fresh;
      current_buffer_size_ = kInitialReadBufferSize;
      read_begin_ = 0;
      read_end_ = unread;
    }
  }
}

int MQTTProtocolHandler::fill_read_buffer()
{
  int ret = MQ_SUCCESS;
  if (!socket_->is_connected()) {
    if (disconnect_received_) {
      LOG_DEBUG("Client {}:{} disconnected", client_ip_.c_str(), client_port_);
    } else {
      LOG_INFO("Client {}:{} disconnected", client_ip_.c_str(), client_port_);
    }
    ret = MQ_ERR_SOCKET;
  } else {
    size_t chunk = current_buffer_size_ - read_end_;
    if (chunk > kMaxRecvChunk) {
      chunk = kMaxRecvChunk;
    }
    int len = static_cast<int>(chunk);
    if (len <= 0) {
      ret = MQ_ERR_MEMORY_ALLOC;
    } else {
      ret = socket_->recv(buffer_ + read_end_, len, watch_.recv_deadline_ms());
      if (MQ_FAIL(ret)) {
        if (ret == MQ_ERR_SOCKET_RECV) {
          if (disconnect_received_) {
            LOG_DEBUG("Client {}:{} recv error, closing connection", client_ip_.c_str(),
                      client_port_);
          } else {
            LOG_INFO("Client {}:{} recv error, closing connection", client_ip_.c_str(),
                     client_port_);
          }
        } else if (disconnect_received_) {
          LOG_DEBUG("Client {}:{} disconnected unexpectedly", client_ip_.c_str(), client_port_);
        } else {
          LOG_INFO("Client {}:{} disconnected unexpectedly", client_ip_.c_str(), client_port_);
        }
      } else if (len == 0) {
        if (disconnect_received_) {
          LOG_DEBUG("Client {}:{} closed connection", client_ip_.c_str(), client_port_);
        } else {
          LOG_INFO("Client {}:{} closed connection", client_ip_.c_str(), client_port_);
        }
        ret = MQ_ERR_SOCKET;
      } else {
        read_end_ += static_cast<size_t>(len);
      }
    }
  }
  return ret;
}

const ProtocolLimits& MQTTProtocolHandler::effective_limits() const
{
  if (protocol_limits_) {
    return *protocol_limits_;
  }
  static const ProtocolLimits defaults = ProtocolLimits::defaults();
  return defaults;
}

void MQTTProtocolHandler::sync_server_flow_limits()
{
  const ProtocolLimits& limits = effective_limits();
  flow_.set_server_limits(limits.max_packet_size, limits.receive_maximum, limits.max_qos);
}

uint32_t MQTTProtocolHandler::inbound_packet_limit() const
{
  return flow_.inbound_limit();
}

void MQTTProtocolHandler::observe_client_flow(uint8_t protocol_version, uint16_t receive_maximum,
                                              uint32_t maximum_packet_size)
{
  if (protocol_version >= 3 && protocol_version <= 5) {
    negotiated_protocol_version_ = protocol_version;
    version_negotiated_ = true;
    if (parser_) {
      parser_->set_protocol_version_hint(protocol_version);
    }
  }
  receive_maximum_ = receive_maximum ? receive_maximum : 65535;
  maximum_packet_size_ = maximum_packet_size ? maximum_packet_size : 268435455;
  flow_.observe_client(receive_maximum_, maximum_packet_size_);
}

uint8_t MQTTProtocolHandler::granted_qos_limit() const
{
  uint8_t cap = flow_.max_qos();
  if (session_manager_ && session_manager_->durable_store() && cap > 1) {
    cap = 1;
  }
  return cap;
}

ConnectionFlow::Qos2Admit MQTTProtocolHandler::admit_inbound_qos2(uint16_t packet_id)
{
  sync_server_flow_limits();
  return flow_.admit_qos2(packet_id);
}

void MQTTProtocolHandler::release_inbound_qos2(uint16_t packet_id)
{
  flow_.release_qos2(packet_id);
}

int MQTTProtocolHandler::claim_outbound_packet_id(uint16_t id, void* arg)
{
  int ret = 0;
  auto* self = static_cast<MQTTProtocolHandler*>(arg);
  if (!self->durable_epoch_ || !self->session_manager_ ||
      !self->session_manager_->durable_store()) {
    ret = 0;
  } else {
    const auto claim = self->session_manager_->durable_store()->claim_live_packet_id(
        from_mqtt_string(self->client_id_), self->durable_epoch_, id);
    switch (claim) {
      case DurableStore::PacketIdClaim::Reserved:
      case DurableStore::PacketIdClaim::Absent:
        return 0;
      case DurableStore::PacketIdClaim::InUse:
        return 1;
      case DurableStore::PacketIdClaim::Quota:
        return 3;
      case DurableStore::PacketIdClaim::Busy:
        return 2;
    }
    ret = 2;
  }
  return ret;
}

ConnectionFlow::Allocation MQTTProtocolHandler::allocate_outbound_packet_id(uint8_t qos)
{
  return flow_.allocate_outbound(&MQTTProtocolHandler::claim_outbound_packet_id, this, qos);
}

void MQTTProtocolHandler::release_outbound_packet_id(uint16_t packet_id)
{
  if (!(!flow_.outbound_holds(packet_id))) {
    flow_.release_outbound(packet_id);
    if (durable_epoch_ && session_manager_ && session_manager_->durable_store()) {
      session_manager_->durable_store()->release_live_packet_id(from_mqtt_string(client_id_),
                                                                durable_epoch_, packet_id);
    }
  }
}

uint16_t MQTTProtocolHandler::get_next_packet_id()
{
  const ConnectionFlow::Allocation allocated = allocate_outbound_packet_id();
  return allocated.status == ConnectionFlow::AllocateStatus::Ready ? allocated.id : 0;
}

int MQTTProtocolHandler::close_for_flow(ReasonCode reason, int err)
{
  int ret = MQ_SUCCESS;
  bool disconnect_sent = false;
  // 协议级别要在 CONNECT 解析成功之后才算谈妥。超大 CONNECT 只能直接关掉。
  if (version_negotiated_ && negotiated_protocol_version_ >= 5 && socket_ &&
      socket_->is_connected()) {
    if (MQ_SUCC(send_disconnect(reason))) {
      disconnect_sent = true;
    }
  }
  if (socket_ && disconnect_sent) {
    (void)socket_->shutdown_write();
  } else if (socket_) {
    socket_->close();
  }
  LOG_WARN("Closing client {}:{} for flow control 0x{:02x}", client_ip_.c_str(), client_port_,
           static_cast<uint8_t>(reason));
  ret = err;
  return ret;
}

int MQTTProtocolHandler::transmit_serialized(const uint8_t* data, size_t size)
{
  return send_data_with_lock(reinterpret_cast<const char*>(data), size);
}

int MQTTProtocolHandler::transmit_parts(const uint8_t* head, size_t head_size, const uint8_t* body,
                                        size_t body_size)
{
  return send_parts_with_lock(head, head_size, body, body_size);
}

bool MQTTProtocolHandler::outbound_exceeds_client_maximum(size_t bytes) const
{
  bool ret = false;
  if (!version_negotiated_ || negotiated_protocol_version_ < 5) {
    ret = false;
  } else {
    ret = flow_.outbound_too_large(bytes);
  }
  return ret;
}

void MQTTProtocolHandler::omit_optional_outbound_properties(Properties& properties)
{
  properties.reason_string.clear();
  properties.user_properties.clear();
  properties.response_information.clear();
  properties.server_reference.clear();
  properties.authentication_method.clear();
  properties.authentication_data.clear();
  properties.assigned_client_identifier.clear();
  properties.content_type.clear();
  properties.response_topic.clear();
  properties.correlation_data.clear();
}

template <typename Serialize>
int MQTTProtocolHandler::send_within_client_limit(Packet* packet, Serialize serialize)
{
  int ret = serialize(packet, serialize_buffer_);
  if (ret != 0) {
    return ret;
  }
  if (outbound_exceeds_client_maximum(serialize_buffer_->size())) {
    omit_optional_outbound_properties(packet->properties);
    ret = serialize(packet, serialize_buffer_);
    if (ret != 0) {
      return ret;
    }
    if (outbound_exceeds_client_maximum(serialize_buffer_->size())) {
      LOG_WARN("Not sending {}-byte packet to client {}:{}, client maximum is {}",
               serialize_buffer_->size(), client_ip_.c_str(), client_port_, maximum_packet_size_);
      return MQ_ERR_PACKET_TOO_LARGE;
    }
  }
  return send_data_with_lock(reinterpret_cast<const char*>(serialize_buffer_->data()),
                             serialize_buffer_->size());
}

namespace {
size_t parsed_packet_size(PacketType type)
{
  switch (type) {
    case PacketType::CONNECT:
      return sizeof(ConnectPacket);
    case PacketType::CONNACK:
      return sizeof(ConnAckPacket);
    case PacketType::PUBLISH:
      return sizeof(PublishPacket);
    case PacketType::PUBACK:
      return sizeof(PubAckPacket);
    case PacketType::PUBREC:
      return sizeof(PubRecPacket);
    case PacketType::PUBREL:
      return sizeof(PubRelPacket);
    case PacketType::PUBCOMP:
      return sizeof(PubCompPacket);
    case PacketType::SUBSCRIBE:
      return sizeof(SubscribePacket);
    case PacketType::SUBACK:
      return sizeof(SubAckPacket);
    case PacketType::UNSUBSCRIBE:
      return sizeof(UnsubscribePacket);
    case PacketType::UNSUBACK:
      return sizeof(UnsubAckPacket);
    case PacketType::PINGREQ:
      return sizeof(PingReqPacket);
    case PacketType::PINGRESP:
      return sizeof(PingRespPacket);
    case PacketType::DISCONNECT:
      return sizeof(DisconnectPacket);
    case PacketType::AUTH:
      return sizeof(AuthPacket);
    default:
      return sizeof(Packet);
  }
}

class ParsedPacketGuard
{
 public:
  ParsedPacketGuard(MQTTAllocator* allocator, Packet* packet)
      : allocator_(allocator), packet_(packet), size_(parsed_packet_size(packet->type))
  {
  }
  ~ParsedPacketGuard()
  {
    packet_->~Packet();
    allocator_->deallocate(packet_, size_);
  }
  ParsedPacketGuard(const ParsedPacketGuard&) = delete;
  ParsedPacketGuard& operator=(const ParsedPacketGuard&) = delete;

 private:
  MQTTAllocator* allocator_;
  Packet* packet_;
  size_t size_;
};
}  // namespace

int MQTTProtocolHandler::parse_packet(size_t packet_size)
{
  int ret = MQ_SUCCESS;
  if (session_manager_) {
    session_manager_->note_bytes_received(packet_size);
  }

  Packet* packet = nullptr;
  packet_type_ = static_cast<uint8_t>(buffer_[read_begin_]) & 0xF0;
  LOG_DEBUG("Parsing packet from client {}:{}, type: 0x{:02x}, size: {}", client_ip_.c_str(),
            client_port_, packet_type_, packet_size);

  ret = parser_->parse_packet(reinterpret_cast<const uint8_t*>(buffer_ + read_begin_), packet_size,
                              &packet);
  if (ret != 0) {
    LOG_ERROR("Failed to parse MQTT packet from client {}:{}, {}, error: {}", client_ip_.c_str(),
              client_port_, packet_size, mqtt_error_string(ret));
    if (ret != MQ_ERR_PACKET_TYPE && ret != MQ_ERR_PROTOCOL && ret != MQ_ERR_MEMORY_ALLOC) {
      ret = MQ_ERR_PACKET_INVALID;
    }
  } else {
    const auto packet_now = ConnectionWatch::now();
    watch_.observe_packet(packet_now);

    LOG_DEBUG("Successfully parsed packet type: 0x{:02x} from client {}:{}",
              static_cast<uint8_t>(packet->type), client_ip_.c_str(), client_port_);

    read_begin_ += packet_size;
    if (read_begin_ == read_end_) {
      read_begin_ = 0;
      read_end_ = 0;
    }
    release_grown_read_buffer();

    // The guard also runs when a handler throws std::bad_alloc on the connection budget.
    ParsedPacketGuard guard(allocator_, packet);

    // Handle packet based on type
    switch (packet->type) {
      case PacketType::CONNECT: {
        LOG_DEBUG("Processing CONNECT packet from client {}:{}", client_ip_.c_str(), client_port_);
        ConnectPacket* connect = reinterpret_cast<ConnectPacket*>(packet);
        ret = handle_connect(connect);
        break;
      }
      case PacketType::CONNACK: {
        LOG_DEBUG("Processing CONNACK packet from client {}:{}", client_ip_.c_str(), client_port_);
        ConnAckPacket* connack = reinterpret_cast<ConnAckPacket*>(packet);
        ret = handle_connack(connack);
        break;
      }
      case PacketType::PUBLISH: {
        LOG_DEBUG("Processing PUBLISH packet from client {}:{}", client_ip_.c_str(), client_port_);
        PublishPacket* publish = reinterpret_cast<PublishPacket*>(packet);
        ret = handle_publish(publish);
        break;
      }
      case PacketType::PUBACK: {
        LOG_DEBUG("Processing PUBACK packet from client {}:{}", client_ip_.c_str(), client_port_);
        PubAckPacket* puback = reinterpret_cast<PubAckPacket*>(packet);
        ret = handle_puback(puback);
        break;
      }
      case PacketType::PUBREC: {
        LOG_DEBUG("Processing PUBREC packet from client {}:{}", client_ip_.c_str(), client_port_);
        PubRecPacket* pubrec = reinterpret_cast<PubRecPacket*>(packet);
        ret = handle_pubrec(pubrec);
        break;
      }
      case PacketType::PUBREL: {
        LOG_DEBUG("Processing PUBREL packet from client {}:{}", client_ip_.c_str(), client_port_);
        PubRelPacket* pubrel = reinterpret_cast<PubRelPacket*>(packet);
        ret = handle_pubrel(pubrel);
        break;
      }
      case PacketType::PUBCOMP: {
        LOG_DEBUG("Processing PUBCOMP packet from client {}:{}", client_ip_.c_str(), client_port_);
        PubCompPacket* pubcomp = reinterpret_cast<PubCompPacket*>(packet);
        ret = handle_pubcomp(pubcomp);
        break;
      }
      case PacketType::SUBSCRIBE: {
        LOG_DEBUG("Processing SUBSCRIBE packet from client {}:{}", client_ip_.c_str(),
                  client_port_);
        SubscribePacket* subscribe = reinterpret_cast<SubscribePacket*>(packet);
        ret = handle_subscribe(subscribe);
        break;
      }
      case PacketType::SUBACK: {
        LOG_DEBUG("Processing SUBACK packet from client {}:{}", client_ip_.c_str(), client_port_);
        SubAckPacket* suback = reinterpret_cast<SubAckPacket*>(packet);
        ret = handle_suback(suback);
        break;
      }
      case PacketType::UNSUBSCRIBE: {
        LOG_DEBUG("Processing UNSUBSCRIBE packet from client {}:{}", client_ip_.c_str(),
                  client_port_);
        UnsubscribePacket* unsubscribe = reinterpret_cast<UnsubscribePacket*>(packet);
        ret = handle_unsubscribe(unsubscribe);
        break;
      }
      case PacketType::UNSUBACK: {
        LOG_DEBUG("Processing UNSUBACK packet from client {}:{}", client_ip_.c_str(), client_port_);
        UnsubAckPacket* unsuback = reinterpret_cast<UnsubAckPacket*>(packet);
        ret = handle_unsuback(unsuback);
        break;
      }
      case PacketType::PINGREQ: {
        LOG_DEBUG("Processing PINGREQ packet from client {}:{}", client_ip_.c_str(), client_port_);
        PingReqPacket* pingreq = reinterpret_cast<PingReqPacket*>(packet);
        ret = handle_pingreq();
        break;
      }
      case PacketType::PINGRESP: {
        LOG_DEBUG("Processing PINGRESP packet from client {}:{}", client_ip_.c_str(), client_port_);
        PingRespPacket* pingresp = reinterpret_cast<PingRespPacket*>(packet);
        ret = handle_pingresp();
        break;
      }
      case PacketType::DISCONNECT: {
        LOG_DEBUG("Processing DISCONNECT packet from client {}:{}", client_ip_.c_str(),
                  client_port_);
        DisconnectPacket* disconnect = reinterpret_cast<DisconnectPacket*>(packet);
        ret = handle_disconnect(disconnect);
        break;
      }
      case PacketType::AUTH: {
        LOG_DEBUG("Processing AUTH packet from client {}:{}", client_ip_.c_str(), client_port_);
        AuthPacket* auth = reinterpret_cast<AuthPacket*>(packet);
        ret = handle_auth(auth);
        break;
      }
      default:
        LOG_WARN("Unsupported packet type: 0x{:02x} from client {}:{}",
                 static_cast<uint8_t>(packet->type), client_ip_.c_str(), client_port_);
        ret = MQ_ERR_PACKET_TYPE;
        break;
    }

    if (ret != 0) {
      LOG_ERROR("Failed to handle packet type: 0x{:02x} from client {}:{}, error: {}",
                static_cast<uint8_t>(packet_type_), client_ip_.c_str(), client_port_, ret);
    } else {
      LOG_DEBUG("Successfully handled packet type: 0x{:02x} from client {}:{}",
                static_cast<uint8_t>(packet_type_), client_ip_.c_str(), client_port_);
    }
  }

  return ret;
}

int MQTTProtocolHandler::ensure_auth_state()
{
  int ret = MQ_SUCCESS;

  if (nullptr == current_user_info_) {
    current_user_info_ = static_cast<auth::UserInfo*>(allocator_->allocate(sizeof(auth::UserInfo)));
    if (nullptr == current_user_info_) {
      LOG_ERROR("Failed to allocate memory for user info");
      ret = MQ_ERR_MEMORY_ALLOC;
    } else {
      new (current_user_info_) auth::UserInfo(allocator_);
    }
  }

  if (MQ_SUCC(ret) && nullptr == current_auth_context_) {
    current_auth_context_ = static_cast<auth::ClientAuthContext*>(
        allocator_->allocate(sizeof(auth::ClientAuthContext)));
    if (nullptr == current_auth_context_) {
      LOG_ERROR("Failed to allocate memory for auth context");
      ret = MQ_ERR_MEMORY_ALLOC;
    } else {
      new (current_auth_context_) auth::ClientAuthContext(allocator_);
    }
  }

  return ret;
}

int MQTTProtocolHandler::reject_connect_request(uint8_t protocol_version, ReasonCode reason_code,
                                                int err_code)
{
  int ret = err_code;
  uint8_t response_version = 5;

  if (3 == protocol_version || 4 == protocol_version) {
    response_version = protocol_version;
  }

  negotiated_protocol_version_ = response_version;
  parser_->set_protocol_version_hint(response_version);

  int send_ret = send_connack(reason_code, false);
  connected_ = false;
  if (socket_) {
    socket_->close();
  }

  if (MQ_SUCC(send_ret)) {
    ret = err_code;
  } else {
    ret = send_ret;
  }

  return ret;
}

int MQTTProtocolHandler::handle_connect(const ConnectPacket* packet)
{
  if (connected_) {
    LOG_WARN("Client {}:{} sent CONNECT while already connected", client_ip_.c_str(), client_port_);
    return MQ_ERR_PROTOCOL;
  }

  int ret = MQ_SUCCESS;
  bool need_reject = false;
  bool session_present = false;
  std::vector<std::pair<std::string, journal::StoredSubscription>> restored_subscriptions;
  ReasonCode reject_reason = ReasonCode::Success;
  auth::AuthResult auth_result = auth::AuthResult::INTERNAL_ERROR;
  MQTTString username{MQTTStrAllocator(allocator_)};
  MQTTString password{MQTTStrAllocator(allocator_)};

  if (nullptr == packet) {
    LOG_ERROR("Invalid CONNECT packet from client {}:{}", client_ip_.c_str(), client_port_);
    ret = MQ_ERR_PACKET_INVALID;
  } else {
    LOG_DEBUG(
        "Processing CONNECT from client {}:{} (protocol: v{}, client_id: {}, clean_start: {})",
        client_ip_.c_str(), client_port_, packet->protocol_version,
        from_mqtt_string(packet->client_id), packet->flags.clean_start);
  }

  if (MQ_SUCC(ret) &&
      !is_supported_protocol_name_version(packet->protocol_name, packet->protocol_version)) {
    LOG_ERROR(
        "Unsupported protocol name/version combination: name='{}', version={} from client {}:{}",
        from_mqtt_string(packet->protocol_name), packet->protocol_version, client_ip_.c_str(),
        client_port_);
    reject_reason = ReasonCode::UnsupportedProtocolVersion;
    ret = MQ_ERR_CONNECT_PROTOCOL;
    need_reject = true;
  }

  if (MQ_SUCC(ret) && (packet->protocol_version == 3 || packet->protocol_version == 4) &&
      !allow_mqtt3x_) {
    LOG_ERROR("MQTT 3.x is disabled, rejecting client {}:{} using version {}", client_ip_.c_str(),
              client_port_, packet->protocol_version);
    reject_reason = ReasonCode::UnsupportedProtocolVersion;
    ret = MQ_ERR_CONNECT_PROTOCOL;
    need_reject = true;
  }

  if (MQ_SUCC(ret) && packet->protocol_version >= 5 &&
      ((packet->properties.has_receive_maximum && packet->properties.receive_maximum == 0) ||
       (packet->properties.has_maximum_packet_size &&
        packet->properties.maximum_packet_size == 0))) {
    LOG_ERROR("CONNECT from client {}:{} uses Receive Maximum or Maximum Packet Size 0",
              client_ip_.c_str(), client_port_);
    reject_reason = ReasonCode::ProtocolError;
    ret = MQ_ERR_CONNECT_PROTOCOL;
    need_reject = true;
  }

  if (MQ_SUCC(ret)) {
    negotiated_protocol_version_ = packet->protocol_version;
    parser_->set_protocol_version_hint(negotiated_protocol_version_);
    sync_server_flow_limits();
    observe_client_flow(packet->protocol_version, packet->properties.receive_maximum,
                        packet->properties.maximum_packet_size);
    client_keep_alive_ = packet->keep_alive;
    client_requested_session_expiry_ = packet->properties.has_session_expiry_interval;
    const uint16_t negotiated = negotiated_keep_alive_seconds(
        packet->keep_alive, effective_limits().keep_alive_max, packet->protocol_version);
    watch_.observe_connect(negotiated, ConnectionWatch::now());
  }

  if (MQ_SUCC(ret) && packet->client_id.empty()) {
    LOG_ERROR("Empty client ID from client {}:{}", client_ip_.c_str(), client_port_);
    reject_reason = ReasonCode::ClientIdentifierNotValid;
    ret = MQ_ERR_CONNECT_CLIENT_ID;
    need_reject = true;
  }

  if (MQ_SUCC(ret) && packet->flags.will_flag) {
    const WillConnectDecision will_decision =
        validate_will_connect(packet->flags.will_qos, packet->flags.will_retain != 0,
                              from_mqtt_string(packet->will_topic), granted_qos_limit(),
                              effective_limits().retain_available);
    if (!will_decision.accept) {
      LOG_WARN("CONNECT will rejected for client {}:{} reason 0x{:02x}", client_ip_.c_str(),
               client_port_, static_cast<uint8_t>(will_decision.reason));
      reject_reason = will_decision.reason;
      ret = MQ_ERR_PACKET_INVALID;
      need_reject = true;
    }
  }

  if (MQ_SUCC(ret) && auth_manager_) {
    ret = ensure_auth_state();
    if (MQ_FAIL(ret)) {
      reject_reason = ReasonCode::ServerUnavailable;
      need_reject = true;
    } else {
      username = packet->username.empty() ? MQTTString("", MQTTStrAllocator(allocator_))
                                          : packet->username;
      password = packet->password.empty() ? MQTTString("", MQTTStrAllocator(allocator_))
                                          : packet->password;

      ret = auth_manager_->authenticate_user(username, password, packet->client_id, client_ip_,
                                             client_port_, auth_result, *current_auth_context_);
      if (MQ_SUCC(ret)) {
        *current_user_info_ = current_auth_context_->user_info;
      } else {
        auth_result = auth::AuthResult::INTERNAL_ERROR;
      }

      if (auth::AuthResult::SUCCESS == auth_result) {
        LOG_INFO("Client {}:{} authenticated successfully as user '{}'", client_ip_.c_str(),
                 client_port_, from_mqtt_string(current_user_info_->username));
        ret = MQ_SUCCESS;
      } else if (auth::AuthResult::INVALID_CREDENTIALS == auth_result ||
                 auth::AuthResult::USER_NOT_FOUND == auth_result) {
        LOG_WARN("Client {}:{} authentication failed for user '{}'", client_ip_.c_str(),
                 client_port_, from_mqtt_string(username));
        reject_reason = ReasonCode::BadUserNameOrPassword;
        ret = MQ_ERR_CONNECT_CREDENTIALS;
        need_reject = true;
      } else if (auth::AuthResult::ACCESS_DENIED == auth_result) {
        LOG_WARN("Client {}:{} authentication denied for user '{}'", client_ip_.c_str(),
                 client_port_, from_mqtt_string(username));
        reject_reason = ReasonCode::NotAuthorized;
        ret = MQ_ERR_CONNECT_NOT_AUTHORIZED;
        need_reject = true;
      } else if (auth::AuthResult::RATE_LIMITED == auth_result) {
        LOG_WARN("Client {}:{} authentication rate limited for user '{}'", client_ip_.c_str(),
                 client_port_, from_mqtt_string(username));
        reject_reason = ReasonCode::ConnectionRateExceeded;
        ret = MQ_ERR_CONNECT_SERVER_UNAVAILABLE;
        need_reject = true;
      } else {
        LOG_ERROR("Client {}:{} authentication failed: internal error for user '{}'",
                  client_ip_.c_str(), client_port_, from_mqtt_string(username));
        reject_reason = ReasonCode::ServerUnavailable;
        ret = MQ_ERR_CONNECT_SERVER_UNAVAILABLE;
        need_reject = true;
      }
    }
  } else if (MQ_SUCC(ret)) {
    static std::atomic<bool> unauthenticated_warned(false);
    if (!unauthenticated_warned.exchange(true, std::memory_order_relaxed)) {
      LOG_WARN(
          "No authentication manager configured, allowing unauthenticated access for client {}:{}",
          client_ip_.c_str(), client_port_);
    } else {
      LOG_DEBUG(
          "No authentication manager configured, allowing unauthenticated access for client {}:{}",
          client_ip_.c_str(), client_port_);
    }
  }

  if (MQ_SUCC(ret) && session_manager_ && session_manager_->durable_store()) {
    auto* store = session_manager_->durable_store();
    uint32_t expiry = packet->protocol_version < 5
                          ? (packet->flags.clean_start ? 0 : store->max_session_expiry())
                          : packet->properties.session_expiry_interval;
    const auto& principal =
        current_auth_context_ ? current_auth_context_->user_info.username : packet->username;
    auto opened = store->connect(from_mqtt_string(packet->client_id), from_mqtt_string(principal),
                                 packet->flags.clean_start, expiry);
    if (opened.ok && opened.overflow_sequence && negotiated_protocol_version_ < 5) {
      store->disconnect(from_mqtt_string(packet->client_id), opened.epoch);
      ret = MQ_ERR_CONNECT_SERVER_UNAVAILABLE;
      reject_reason = ReasonCode::ServerUnavailable;
      need_reject = true;
    } else if (!opened.ok) {
      ret =
          opened.not_authorized ? MQ_ERR_CONNECT_NOT_AUTHORIZED : MQ_ERR_CONNECT_SERVER_UNAVAILABLE;
      reject_reason =
          opened.not_authorized ? ReasonCode::NotAuthorized : ReasonCode::ServerUnavailable;
      need_reject = true;
    } else {
      durable_epoch_ = opened.epoch;
      durable_gap_ = opened.overflow_sequence;
      durable_revision_ = opened.revision;
      session_present = opened.present;
      session_expiry_interval_ = std::min(expiry, store->max_session_expiry());
      restored_subscriptions = std::move(opened.subscriptions);
    }
  }

  if (MQ_SUCC(ret)) {
    client_id_ = MQTTString(packet->client_id.begin(), packet->client_id.end(),
                            MQTTStrAllocator(allocator_));
    connected_ = true;

    LOG_DEBUG("Client {}:{} connected successfully with client_id: {}", client_ip_.c_str(),
              client_port_, from_mqtt_string(client_id_));

    ret = register_session_with_manager();
    if (MQ_FAIL(ret)) {
      connected_ = false;
      if (durable_epoch_ && session_manager_ && session_manager_->durable_store()) {
        session_manager_->durable_store()->disconnect(from_mqtt_string(client_id_), durable_epoch_);
        durable_epoch_ = 0;
      }
      if (ret == MQ_ERR_TIMEOUT_V2) {
        reject_reason = ReasonCode::ServerUnavailable;
        need_reject = true;
      }
    } else if (session_manager_) {
      // 旧连接的清理已经结束。在下一次让出之前取消或立刻到期它的延迟遗嘱。
      session_manager_->will_scheduler().observe_connect(
          from_mqtt_string(client_id_), packet->flags.clean_start != 0, session_present);
    }
  }

  if (MQ_SUCC(ret) && session_manager_ && session_manager_->durable_store()) {
    // Ownership must change before filters become visible. Otherwise the old
    // socket's cleanup can erase the new connection's restored QoS 0 filters.
    session_manager_->unsubscribe_all_topics(client_id_);
    try {
      for (const auto& sub : restored_subscriptions) {
        auto filter = to_mqtt_string(sub.first, allocator_);
        SubscriptionOptions restored;
        restored.qos = sub.second.qos;
        restored.no_local = sub.second.no_local;
        restored.retain_as_published = sub.second.retain_as_published;
        restored.retain_handling = sub.second.retain_handling;
        if (MQ_FAIL(add_subscription(filter, restored)) ||
            MQ_FAIL(session_manager_->subscribe_topic_with_router(filter, client_id_, restored))) {
          ret = MQ_ERR_CONNECT_SERVER_UNAVAILABLE;
          break;
        }
      }
    } catch (const std::exception&) {
      ret = MQ_ERR_CONNECT_SERVER_UNAVAILABLE;
    }
    if (MQ_FAIL(ret)) {
      session_manager_->durable_store()->disconnect(from_mqtt_string(client_id_), durable_epoch_);
      durable_epoch_ = 0;
      session_manager_->unsubscribe_all_topics(client_id_);
      session_manager_->unregister_session(client_id_);
      connected_ = false;
      ret = MQ_ERR_CONNECT_SERVER_UNAVAILABLE;
      reject_reason = ReasonCode::ServerUnavailable;
      need_reject = true;
    }
  }

  if (MQ_SUCC(ret) && session_manager_) {
    MQTTString router_username{MQTTStrAllocator(allocator_)};
    if (!packet->username.empty()) {
      router_username = packet->username;
    }

    int router_ret = session_manager_->notify_router_client_connect(
        client_id_, router_username, packet->protocol_version, packet->keep_alive,
        packet->flags.clean_start);
    if (MQ_SUCC(router_ret)) {
      LOG_DEBUG("Successfully notified router about client connect: {}",
                from_mqtt_string(client_id_));
    } else {
      LOG_DEBUG("Failed to notify router about client connect: {}, error: {}",
                from_mqtt_string(client_id_), router_ret);
    }
  }

  if (MQ_SUCC(ret)) {
    ret = remember_will(packet);
    if (MQ_FAIL(ret)) {
      if (session_manager_ && !client_id_.empty()) {
        session_manager_->unsubscribe_all_topics(client_id_);
        MQTTString disconnect_reason("will storage failed", MQTTStrAllocator(allocator_));
        session_manager_->notify_router_client_disconnect(client_id_, disconnect_reason);
        session_manager_->unregister_session(client_id_);
      }
      if (durable_epoch_ && session_manager_ && session_manager_->durable_store()) {
        session_manager_->durable_store()->disconnect(from_mqtt_string(client_id_), durable_epoch_);
        durable_epoch_ = 0;
      }
      connected_ = false;
      reject_reason = ReasonCode::QuotaExceeded;
      need_reject = true;
    }
  }

  if (MQ_SUCC(ret)) {
    ret = send_connack(ReasonCode::Success, session_present);
    if (MQ_SUCC(ret) && durable_epoch_) {
      durable_running_ = true;
      durable_task_ = runtime::current_runtime().spawn(
          [](void* arg) -> void* {
            static_cast<MQTTProtocolHandler*>(arg)->pump_durable();
            return nullptr;
          },
          this, 128 * 1024);
      if (!durable_task_.is_valid()) {
        durable_running_ = false;
        socket_->close();
        ret = MQ_ERR_MEMORY_ALLOC;
      }
    }
  } else if (need_reject && nullptr != packet) {
    ret = reject_connect_request(packet->protocol_version, reject_reason, ret);
  }

  return ret;
}

int MQTTProtocolHandler::handle_connack(const ConnAckPacket* packet)
{
  int ret = 0;
  if (!connected_) {
    LOG_ERROR("Received CONNACK but not connected");
    ret = MQ_ERR_SESSION_NOT_CONNECTED;
  } else if (packet->reason_code != ReasonCode::Success) {
    LOG_ERROR("Connection refused with reason code: 0x{:02x}",
              static_cast<uint8_t>(packet->reason_code));
    ret = MQ_ERR_CONNECT;
  } else {
    // 处理会话属性
    session_properties_ = packet->properties;
    session_expiry_interval_ = packet->properties.session_expiry_interval;
    receive_maximum_ = packet->properties.receive_maximum;
    maximum_packet_size_ = packet->properties.maximum_packet_size;
    topic_alias_maximum_ = packet->properties.topic_alias_maximum;
    request_response_information_ = packet->properties.request_response_information;
    request_problem_information_ = packet->properties.request_problem_information;
    ret = MQ_SUCCESS;
  }
  return ret;
}

InboundTopicAliases::Result MQTTProtocolHandler::apply_inbound_topic_alias(PublishPacket* packet)
{
  InboundTopicAliases::Result ret{};
  if (packet == nullptr) {
    ret = InboundTopicAliases::Result::Invalid;
  } else {
    const InboundTopicAliases::Result result =
        inbound_aliases_.apply(packet->properties.has_topic_alias, packet->properties.topic_alias,
                               effective_limits().topic_alias_maximum, packet->topic_name);
    if (result == InboundTopicAliases::Result::Unused ||
        result == InboundTopicAliases::Result::Resolved) {
      packet->properties.topic_alias = 0;
      packet->properties.has_topic_alias = false;
    }
    ret = std::move(result);
  }
  return ret;
}

ReasonCode MQTTProtocolHandler::decide_publish_ack(int forward_ret, const FanoutResult& fanout,
                                                   uint8_t qos, bool& close_connection) const
{
  ReasonCode reason = ReasonCode::Success;
  close_connection = false;
  const bool v5 = negotiated_protocol_version_ >= 5;
  const bool all_quota_rejected = fanout.matched > 0 && fanout.accepted == 0 &&
                                  fanout.rejected_quota > 0 && !fanout.durable_accepted;
  const bool quota_disconnect = effective_limits().v3_quota_exceeded_action == "disconnect";
  if (forward_ret < 0) {
    if (forward_ret == MQ_ERR_PUBLISH_QUOTA && v5 && (qos == 1 || qos == 2)) {
      reason = ReasonCode::QuotaExceeded;
      if (session_manager_) {
        session_manager_->note_publish_quota_nack();
      }
    } else {
      close_connection = true;
    }
  } else if (qos != 0 && all_quota_rejected) {
    if (v5) {
      reason = ReasonCode::QuotaExceeded;
      if (session_manager_) {
        session_manager_->note_publish_quota_nack();
      }
    } else if (quota_disconnect) {
      close_connection = true;
    } else if (session_manager_) {
      session_manager_->note_publish_quota_acked_v3();
    }
  }
  return reason;
}

int MQTTProtocolHandler::handle_publish(PublishPacket* packet)
{
  int ret = MQ_SUCCESS;
  bool auth_denied = false;
  bool finished = false;
  auth::AuthResult auth_result = auth::AuthResult::INTERNAL_ERROR;

  if (nullptr == packet) {
    LOG_ERROR("Invalid PUBLISH packet from client {}:{}", client_ip_.c_str(), client_port_);
    ret = MQ_ERR_PACKET_INVALID;
  } else {
    if (session_manager_) {
      session_manager_->note_publish_received(packet->payload.size());
    }
    LOG_DEBUG("Processing PUBLISH from client {}:{} (topic: {}, qos: {}, retain: {})",
              client_ip_.c_str(), client_port_, from_mqtt_string(packet->topic_name), packet->qos,
              packet->retain);
  }

  if (MQ_SUCC(ret) && !connected_) {
    LOG_ERROR("Client {}:{} not connected", client_ip_.c_str(), client_port_);
    ret = MQ_ERR_SESSION_NOT_CONNECTED;
  }

  if (MQ_SUCC(ret)) {
    const InboundTopicAliases::Result alias = apply_inbound_topic_alias(packet);
    const ReasonCode alias_reason = inbound_alias_disconnect_reason(alias);
    if (alias_reason != ReasonCode::Success) {
      LOG_WARN("Inbound topic alias rejected for client {}:{} reason 0x{:02x}", client_ip_.c_str(),
               client_port_, static_cast<uint8_t>(alias_reason));
      ret = close_for_flow(alias_reason, MQ_ERR_FLOW_CLOSED);
      finished = true;
    }
  }

  if (!finished && MQ_SUCC(ret) && packet->topic_name.empty()) {
    LOG_ERROR("Empty topic name from client {}:{}", client_ip_.c_str(), client_port_);
    ret = MQ_ERR_PUBLISH_TOPIC;
  }

  if (!finished && MQ_SUCC(ret) && packet->qos > 2) {
    LOG_ERROR("Invalid QoS level: {} from client {}:{}", packet->qos, client_ip_.c_str(),
              client_port_);
    ret = close_for_flow(ReasonCode::ProtocolError, MQ_ERR_FLOW_CLOSED);
    finished = true;
  }

  if (!finished && MQ_SUCC(ret) && (packet->qos == 1 || packet->qos == 2) &&
      packet->packet_id == 0) {
    ret = close_for_flow(ReasonCode::ProtocolError, MQ_ERR_FLOW_CLOSED);
    finished = true;
  }

  if (!finished) {
    sync_server_flow_limits();
  }
  if (!finished && MQ_SUCC(ret) && packet->retain && !effective_limits().retain_available) {
    LOG_WARN("Client {}:{} published with retain while retain is disabled", client_ip_.c_str(),
             client_port_);
    ret = close_for_flow(ReasonCode::RetainNotSupported, MQ_ERR_FLOW_CLOSED);
    finished = true;
  }

  if (!finished && MQ_SUCC(ret) && packet->qos > granted_qos_limit()) {
    LOG_WARN("PUBLISH QoS {} exceeds maximum {} from client {}:{}", packet->qos,
             granted_qos_limit(), client_ip_.c_str(), client_port_);
    ret = close_for_flow(ReasonCode::QoSNotSupported, MQ_ERR_FLOW_CLOSED);
    finished = true;
  }

  bool qos2_tracked = false;
  if (!finished && MQ_SUCC(ret) && packet->qos == 2) {
    switch (flow_.admit_qos2(packet->packet_id)) {
      case ConnectionFlow::Qos2Admit::Duplicate:
        LOG_DEBUG("Duplicate QoS 2 PUBLISH {} from client {}:{}, resending PUBREC",
                  packet->packet_id, client_ip_.c_str(), client_port_);
        ret = send_pubrec(packet->packet_id, ReasonCode::Success);
        finished = true;
        break;
      case ConnectionFlow::Qos2Admit::Exceeded:
        LOG_WARN("Inbound receive maximum {} exceeded by client {}:{}",
                 flow_.server_receive_maximum(), client_ip_.c_str(), client_port_);
        ret = close_for_flow(ReasonCode::ReceiveMaximumExceeded, MQ_ERR_FLOW_CLOSED);
        finished = true;
        break;
      case ConnectionFlow::Qos2Admit::Forward:
        qos2_tracked = true;
        break;
    }
  }

  if (!finished && MQ_SUCC(ret) && auth_manager_ && current_auth_context_) {
    (void)auth_manager_->check_publish(*current_auth_context_, packet->topic_name, packet->payload,
                                       auth_result);

    if (auth::AuthResult::SUCCESS != auth_result) {
      LOG_WARN("Client {}:{} publish authorization failed for topic '{}'", client_ip_.c_str(),
               client_port_, from_mqtt_string(packet->topic_name));
      auth_denied = true;
      const bool denied = auth_result == auth::AuthResult::ACCESS_DENIED ||
                          auth_result == auth::AuthResult::INVALID_CREDENTIALS ||
                          auth_result == auth::AuthResult::USER_NOT_FOUND;
      const auto reason = denied ? ReasonCode::NotAuthorized : ReasonCode::UnspecifiedError;
      if (negotiated_protocol_version_ < 5 || packet->qos == 0) {
        ret = denied ? MQ_ERR_CONNECT_NOT_AUTHORIZED : MQ_ERR_AUTH_UNAVAILABLE;
      } else if (1 == packet->qos) {
        ret = send_puback(packet->packet_id, reason);
      } else if (2 == packet->qos) {
        if (qos2_tracked) {
          release_inbound_qos2(packet->packet_id);
          qos2_tracked = false;
        }
        ret = send_pubrec(packet->packet_id, reason);
      } else {
        ret = MQ_SUCCESS;
      }
    } else {
      LOG_DEBUG("Client {}:{} authorized to publish to topic: {}", client_ip_.c_str(), client_port_,
                from_mqtt_string(packet->topic_name));
    }
  }

  if (!finished && MQ_SUCC(ret) && !auth_denied) {
    LOG_DEBUG("Successfully processed PUBLISH from client {}:{} (payload size: {})",
              client_ip_.c_str(), client_port_, packet->payload.size());

    ReasonCode ack_reason = ReasonCode::Success;
    if (session_manager_) {
      FanoutResult fanout;
      int forward_ret = session_manager_->forward_publish_via_router(
          packet->topic_name, *packet, client_id_, fanout,
          effective_limits().publish_backpressure_max_wait_ms);
      if (forward_ret >= 0) {
        LOG_DEBUG("Successfully forwarded PUBLISH message to {} subscribers for topic: {}",
                  forward_ret, from_mqtt_string(packet->topic_name));
      } else {
        LOG_WARN("Failed to forward PUBLISH message to subscribers for topic: {}, error: {}",
                 from_mqtt_string(packet->topic_name), forward_ret);
      }
      bool close_connection = false;
      ack_reason = decide_publish_ack(forward_ret, fanout, packet->qos, close_connection);
      if (close_connection) {
        // No positive acknowledgement before the durable transaction commits.
        if (socket_) {
          socket_->close();
        }
        ret = forward_ret < 0 ? forward_ret : MQ_ERR_PUBLISH_QUOTA;
        finished = true;
      } else if (ack_reason == ReasonCode::QuotaExceeded && packet->qos == 2 && qos2_tracked) {
        release_inbound_qos2(packet->packet_id);
        qos2_tracked = false;
      }
    } else {
      LOG_WARN("Session manager not available, cannot forward PUBLISH message for topic: {}",
               from_mqtt_string(packet->topic_name));
    }

    if (!finished && 1 == packet->qos) {
      ret = send_puback(packet->packet_id, ack_reason);
    } else if (!finished && 2 == packet->qos) {
      ret = send_pubrec(packet->packet_id, ack_reason);
    }
  }

  return ret;
}

int MQTTProtocolHandler::handle_puback(const PubAckPacket* packet)
{
  if (!connected_) {
    LOG_ERROR("Received PUBACK but not connected");
    return MQ_ERR_SESSION_NOT_CONNECTED;
  }

  if (flow_.classify_outbound_ack(packet->packet_id, ConnectionFlow::AckKind::PubAck) ==
      ConnectionFlow::AckDisposition::Unexpected) {
    return fail_protocol(ReasonCode::ProtocolError, MQ_ERR_PACKET_TYPE);
  }
  if (durable_epoch_ && session_manager_ && session_manager_->durable_store()) {
    auto result = session_manager_->durable_store()->acknowledge(
        from_mqtt_string(client_id_), durable_epoch_, packet->packet_id, false);
    if (!result.ok) {
      if (socket_)
        socket_->close();
      return MQ_ERR_INTERNAL;
    }
  }
  release_outbound_packet_id(packet->packet_id);
  if (packet->reason_code != ReasonCode::Success) {
    LOG_WARN("PUBACK with reason code: 0x{:02x}", static_cast<uint8_t>(packet->reason_code));
  }

  return MQ_SUCCESS;
}

int MQTTProtocolHandler::handle_pubrec(const PubRecPacket* packet)
{
  int ret = 0;
  if (!connected_) {
    LOG_ERROR("Received PUBREC but not connected");
    ret = MQ_ERR_SESSION_NOT_CONNECTED;
  } else if (flow_.classify_outbound_ack(packet->packet_id, ConnectionFlow::AckKind::PubRec) ==
             ConnectionFlow::AckDisposition::Unexpected) {
    ret = fail_protocol(ReasonCode::ProtocolError, MQ_ERR_PACKET_TYPE);
  } else if (static_cast<uint8_t>(packet->reason_code) >= 0x80) {
    LOG_WARN("PUBREC with reason code: 0x{:02x}", static_cast<uint8_t>(packet->reason_code));
    release_outbound_packet_id(packet->packet_id);
    ret = MQ_SUCCESS;
  } else {
    flow_.mark_awaiting_pubcomp(packet->packet_id);
    ret = send_pubrel(packet->packet_id, ReasonCode::Success);
  }
  return ret;
}

int MQTTProtocolHandler::handle_pubrel(const PubRelPacket* packet)
{
  int ret = 0;
  if (!connected_) {
    LOG_ERROR("Received PUBREL but not connected");
    ret = MQ_ERR_SESSION_NOT_CONNECTED;
  } else {
    if (packet->reason_code != ReasonCode::Success) {
      LOG_WARN("PUBREL with reason code: 0x{:02x}", static_cast<uint8_t>(packet->reason_code));
    }
    release_inbound_qos2(packet->packet_id);
    ret = send_pubcomp(packet->packet_id, ReasonCode::Success);
  }
  return ret;
}

int MQTTProtocolHandler::handle_pubcomp(const PubCompPacket* packet)
{
  int ret = 0;
  if (!connected_) {
    LOG_ERROR("Received PUBCOMP but not connected");
    ret = MQ_ERR_SESSION_NOT_CONNECTED;
  } else if (flow_.classify_outbound_ack(packet->packet_id, ConnectionFlow::AckKind::PubComp) ==
             ConnectionFlow::AckDisposition::Unexpected) {
    ret = fail_protocol(ReasonCode::ProtocolError, MQ_ERR_PACKET_TYPE);
  } else {
    release_outbound_packet_id(packet->packet_id);
    if (packet->reason_code != ReasonCode::Success) {
      LOG_WARN("PUBCOMP with reason code: 0x{:02x}", static_cast<uint8_t>(packet->reason_code));
    }
    ret = MQ_SUCCESS;
  }
  return ret;
}

int MQTTProtocolHandler::handle_suback(const SubAckPacket* packet)
{
  int ret = 0;
  if (!connected_) {
    LOG_ERROR("Received SUBACK but not connected");
    ret = MQ_ERR_SESSION_NOT_CONNECTED;
  } else {
    // 处理SUBACK响应
    for (size_t i = 0; i < packet->reason_codes.size(); ++i) {
      if (packet->reason_codes[i] != ReasonCode::Success) {
        LOG_WARN("Subscription {} failed with reason code: 0x{:02x}", i,
                 static_cast<uint8_t>(packet->reason_codes[i]));
      }
    }
    ret = MQ_SUCCESS;
  }
  return ret;
}

int MQTTProtocolHandler::handle_unsubscribe(const UnsubscribePacket* packet)
{
  if (!connected_) {
    LOG_ERROR("Received UNSUBSCRIBE but not connected");
    return MQ_ERR_SESSION_NOT_CONNECTED;
  }

  // 处理取消订阅
  std::vector<ReasonCode> reason_codes;
  for (const MQTTString& topic : packet->topic_filters) {
    if (durable_epoch_) {
      auto result = session_manager_->durable_store()->unsubscribe(
          from_mqtt_string(client_id_), durable_epoch_, from_mqtt_string(topic));
      if (!result.ok) {
        if (socket_)
          socket_->close();
        return MQ_ERR_INTERNAL;
      }
    }
    // 从本地存储中移除订阅
    remove_subscription(topic);

    // 从全局session manager的topic tree中移除订阅（包括路由器）
    if (session_manager_) {
      int ret = session_manager_->unsubscribe_topic_with_router(topic, client_id_);
      if (MQ_FAIL(ret)) {
        LOG_WARN(
            "Failed to unregister subscription with session manager for client {}:{}, topic: {}, "
            "error: {}",
            client_ip_.c_str(), client_port_, from_mqtt_string(topic), ret);
      } else {
        LOG_DEBUG(
            "Successfully unregistered subscription with session manager for client {}:{}, topic: "
            "{}",
            client_ip_.c_str(), client_port_, from_mqtt_string(topic));
      }
    }

    reason_codes.push_back(ReasonCode::Success);
    LOG_DEBUG("Successfully unsubscribed client {}:{} from topic: {}", client_ip_.c_str(),
              client_port_, from_mqtt_string(topic));
  }

  // 发送UNSUBACK
  return send_unsuback(packet->packet_id, reason_codes);
}

int MQTTProtocolHandler::handle_unsuback(const UnsubAckPacket* packet)
{
  int ret = 0;
  if (!connected_) {
    LOG_ERROR("Received UNSUBACK but not connected");
    ret = MQ_ERR_SESSION_NOT_CONNECTED;
  } else {
    // 处理UNSUBACK响应
    for (size_t i = 0; i < packet->reason_codes.size(); ++i) {
      if (packet->reason_codes[i] != ReasonCode::Success) {
        LOG_WARN("Unsubscribe {} failed with reason code: 0x{:02x}", i,
                 static_cast<uint8_t>(packet->reason_codes[i]));
      }
    }
    ret = MQ_SUCCESS;
  }
  return ret;
}

int MQTTProtocolHandler::handle_pingreq()
{
  int ret = 0;
  LOG_DEBUG("Processing PINGREQ from client {}:{}", client_ip_.c_str(), client_port_);
  if (!connected_) {
    LOG_ERROR("Received PINGREQ but client {}:{} not connected", client_ip_.c_str(), client_port_);
    ret = MQ_ERR_SESSION_NOT_CONNECTED;
  } else {
    LOG_DEBUG("Sending PINGRESP to client {}:{}", client_ip_.c_str(), client_port_);
    ret = send_pingresp();
  }
  return ret;
}

int MQTTProtocolHandler::handle_pingresp()
{
  int ret = 0;
  if (!connected_) {
    LOG_ERROR("Received PINGRESP but not connected");
    ret = MQ_ERR_SESSION_NOT_CONNECTED;
  } else {
    ret = MQ_SUCCESS;
  }
  return ret;
}

int MQTTProtocolHandler::handle_disconnect(const DisconnectPacket* packet)
{
  int ret = MQ_SUCCESS;
  disconnect_received_ = true;
  LOG_DEBUG("Processing DISCONNECT from client {}:{} (reason: 0x{:02x})", client_ip_.c_str(),
            client_port_, static_cast<uint8_t>(packet->reason_code));

  if (!connected_) {
    LOG_ERROR("Received DISCONNECT but client {}:{} not connected", client_ip_.c_str(),
              client_port_);
    ret = MQ_ERR_SESSION_NOT_CONNECTED;
  } else if (durable_epoch_ && packet->properties.has_session_expiry_interval &&
             session_expiry_interval_ == 0 && packet->properties.session_expiry_interval != 0) {
    if (socket_) {
      socket_->close();
    }
    ret = MQ_ERR_PACKET_INVALID;
  } else {
    if (durable_epoch_ && packet->properties.has_session_expiry_interval) {
      session_expiry_interval_ = std::min(packet->properties.session_expiry_interval,
                                          session_manager_->durable_store()->max_session_expiry());
      session_manager_->durable_store()->disconnect(from_mqtt_string(client_id_), durable_epoch_,
                                                    packet->properties.session_expiry_interval);
    } else if (packet->properties.has_session_expiry_interval) {
      session_expiry_interval_ = packet->properties.session_expiry_interval;
    }
    // 0x00 丢弃遗嘱。0x04 以及其他原因码都要发布。
    will_discard_ = packet->reason_code == ReasonCode::NormalDisconnection;
    // Unregister from session manager before marking as disconnected
    cleanup_session_registration("on DISCONNECT packet");
    LOG_INFO("Client {}:{} disconnected with reason code: 0x{:02x}", client_ip_.c_str(),
             client_port_, static_cast<uint8_t>(packet->reason_code));

    // 关闭socket连接
    if (socket_) {
      LOG_DEBUG("Closing socket for client {}:{}", client_ip_.c_str(), client_port_);
      socket_->close();
    }
  }

  return ret;
}

int MQTTProtocolHandler::handle_auth(const AuthPacket* packet)
{
  int ret = 0;
  if (negotiated_protocol_version_ < 5) {
    LOG_WARN("Received AUTH in MQTT 3.x session from client {}:{}", client_ip_.c_str(),
             client_port_);
    if (socket_) {
      socket_->close();
    }
    ret = MQ_ERR_PACKET_TYPE;
  } else if (!connected_) {
    LOG_ERROR("Received AUTH but not connected");
    ret = MQ_ERR_SESSION_NOT_CONNECTED;
  } else {
    // 处理认证
    if (packet->reason_code != ReasonCode::Success) {
      LOG_WARN("Authentication failed with reason code: 0x{:02x}",
               static_cast<uint8_t>(packet->reason_code));
      ret = MQ_ERR_CONNECT_CREDENTIALS;
    } else {
      ret = MQ_SUCCESS;
    }
  }
  return ret;
}

int MQTTProtocolHandler::handle_subscribe(const SubscribePacket* packet)
{
  int ret = MQ_SUCCESS;
  std::vector<ReasonCode> reason_codes;

  if (nullptr == packet) {
    LOG_ERROR("Invalid SUBSCRIBE packet from client {}:{}", client_ip_.c_str(), client_port_);
    ret = MQ_ERR_PACKET_INVALID;
  } else {
    LOG_DEBUG("Processing SUBSCRIBE from client {}:{} (packet_id: {})", client_ip_.c_str(),
              client_port_, packet->packet_id);
  }

  if (MQ_SUCC(ret) && packet->properties.subscription_identifier != 0) {
    LOG_WARN("Client {}:{} sent a Subscription Identifier, which is not supported",
             client_ip_.c_str(), client_port_);
    return close_for_flow(ReasonCode::SubscriptionIdentifiersNotSupported, MQ_ERR_FLOW_CLOSED);
  }

  const auto suback_failure = [this](ReasonCode code) {
    return negotiated_protocol_version_ >= 5 ? code : ReasonCode::UnspecifiedError;
  };

  struct RetainedGrant
  {
    MQTTString topic;
    SubscriptionOptions options;
    bool existed;
    RetainMatchResult matched;
  };
  std::vector<RetainedGrant> retained_grants;

  if (MQ_SUCC(ret)) {
    for (const TopicSubscription& subscription : packet->subscriptions) {
      const MQTTString& topic = subscription.topic_filter;
      SubscriptionOptions granted = subscription.options;
      const uint8_t requested_qos = granted.qos;
      // 授予值不超过服务器上限。持久化会话的上限同时不超过 1。
      const uint8_t qos_cap = granted_qos_limit();
      if (granted.qos <= 2 && granted.qos > qos_cap) {
        granted.qos = qos_cap;
      }
      int add_ret = MQ_SUCCESS;
      int subscribe_ret = MQ_SUCCESS;
      int rollback_ret = MQ_SUCCESS;
      bool local_added = false;
      bool existed = false;
      SubscriptionOptions previous_options;
      for (const LocalSubscription& current : subscriptions_) {
        if (current.filter == topic) {
          existed = true;
          previous_options = current.options;
          break;
        }
      }
      ReasonCode reason_code = ReasonCode::UnspecifiedError;
      auth::AuthResult auth_result = auth::AuthResult::INTERNAL_ERROR;
      const bool shared = is_shared_subscription_filter(topic);
      const bool wildcard_rejected =
          !effective_limits().wildcard_subscription_available && topic_filter_has_wildcard(topic);

      LOG_DEBUG("Client {}:{} subscribing to topic: {} with QoS: {}", client_ip_.c_str(),
                client_port_, from_mqtt_string(topic), granted.qos);

      if (shared) {
        reason_code = suback_failure(ReasonCode::SharedSubscriptionsNotSupported);
      } else if (wildcard_rejected) {
        reason_code = suback_failure(ReasonCode::WildcardSubscriptionsNotSupported);
      } else if (auth_manager_ && current_auth_context_) {
        (void)auth_manager_->check_topic_access(*current_auth_context_, topic,
                                                auth::Permission::READ, auth_result);
        if (auth::AuthResult::SUCCESS != auth_result) {
          LOG_WARN("Client {}:{} denied subscription to topic '{}': insufficient permissions",
                   client_ip_.c_str(), client_port_, from_mqtt_string(topic));
          reason_code = ReasonCode::NotAuthorized;
        } else {
          LOG_DEBUG("Client {}:{} authorized to subscribe to topic: {}", client_ip_.c_str(),
                    client_port_, from_mqtt_string(topic));
        }
      } else {
        auth_result = auth::AuthResult::SUCCESS;
      }

      if (!shared && !wildcard_rejected && auth::AuthResult::SUCCESS == auth_result) {
        if (requested_qos > 2) {
          LOG_WARN("Unsupported QoS level {} for topic {} from client {}:{}", requested_qos,
                   from_mqtt_string(topic), client_ip_.c_str(), client_port_);
          reason_code = ReasonCode::QoSNotSupported;
        } else {
          bool recorded_present = false;
          add_ret = add_subscription(topic, granted, &recorded_present);
          if (MQ_SUCC(add_ret)) {
            local_added = true;
            existed = recorded_present;
            reason_code = static_cast<ReasonCode>(granted.qos);
          } else {
            LOG_WARN("Failed to add local subscription for client {}:{}, topic: {}, error: {}",
                     client_ip_.c_str(), client_port_, from_mqtt_string(topic), add_ret);
            reason_code = ReasonCode::UnspecifiedError;
          }
        }
      }

      auto rollback_local = [&]() {
        rollback_ret = existed ? add_subscription(topic, previous_options, nullptr)
                               : remove_subscription(topic);
        if (MQ_FAIL(rollback_ret) && MQ_ERR_NOT_FOUND_V2 != rollback_ret) {
          LOG_WARN("Failed to rollback local subscription for client {}:{}, topic: {}, error: {}",
                   client_ip_.c_str(), client_port_, from_mqtt_string(topic), rollback_ret);
        }
      };
      journal::StoredSubscription record;
      record.qos = granted.qos;
      record.no_local = granted.no_local;
      record.retain_as_published = granted.retain_as_published;
      record.retain_handling = granted.retain_handling;
      journal::StoredSubscription previous_record;
      previous_record.qos = previous_options.qos;
      previous_record.no_local = previous_options.no_local;
      previous_record.retain_as_published = previous_options.retain_as_published;
      previous_record.retain_handling = previous_options.retain_handling;

      if (local_added && session_manager_) {
        // 路由 RPC 在保留锁外。失败时本地订阅还没进主题树。
        subscribe_ret =
            session_manager_->announce_subscription_to_router(topic, client_id_, granted);
        if (MQ_FAIL(subscribe_ret)) {
          LOG_WARN(
              "Failed to register subscription with router for client {}:{}, topic: {}, error: {}",
              client_ip_.c_str(), client_port_, from_mqtt_string(topic), subscribe_ret);
          rollback_local();
          local_added = false;
          reason_code = ReasonCode::UnspecifiedError;
        }
      }

      DurableStore::Result admitted;
      bool admitted_durable = false;
      RetainMatchResult matched;
      if (local_added && session_manager_) {
        for (;;) {
          RetainReplayGuard guard = session_manager_->lock_retain_replay();
          if (durable_epoch_) {
            admitted = session_manager_->durable_store()->subscribe(
                from_mqtt_string(client_id_), durable_epoch_, from_mqtt_string(topic), record,
                false, true);
            if (admitted.deferred) {
              guard.unlock();
              runtime::current_runtime().wait(-1, 0, 1);
              continue;
            }
            if (!admitted.ok) {
              guard.unlock();
              rollback_local();
              local_added = false;
              reason_code = admitted.quota_exceeded ? ReasonCode::QuotaExceeded
                                                    : ReasonCode::UnspecifiedError;
              break;
            }
            admitted_durable = true;
          }
          subscribe_ret = session_manager_->subscribe_topic(topic, client_id_, granted);
          if (MQ_FAIL(subscribe_ret)) {
            guard.unlock();
            LOG_WARN(
                "Failed to register subscription with session manager for client {}:{}, topic: {}, "
                "error: {}",
                client_ip_.c_str(), client_port_, from_mqtt_string(topic), subscribe_ret);
            if (admitted_durable) {
              DurableStore::await(admitted);
              if (admitted.ok) {
                auto* store = session_manager_->durable_store();
                auto restored = existed
                                    ? store->subscribe(from_mqtt_string(client_id_), durable_epoch_,
                                                       from_mqtt_string(topic), previous_record)
                                    : store->unsubscribe(from_mqtt_string(client_id_),
                                                         durable_epoch_, from_mqtt_string(topic));
                if (!restored.ok) {
                  if (socket_)
                    socket_->close();
                  return MQ_ERR_INTERNAL;
                }
              }
            }
            rollback_local();
            local_added = false;
            reason_code = ReasonCode::UnspecifiedError;
            break;
          }
          if (retain_handling_delivers(granted.retain_handling, existed))
            matched = session_manager_->match_retained(from_mqtt_string(topic));
          LOG_DEBUG(
              "Successfully registered subscription with session manager for client {}:{}, topic: "
              "{}",
              client_ip_.c_str(), client_port_, from_mqtt_string(topic));
          break;
        }
      }
      if (local_added && admitted_durable) {
        DurableStore::await(admitted);
        if (!admitted.ok) {
          LOG_WARN("Persistent subscribe was not durable for {}: {}", from_mqtt_string(client_id_),
                   admitted.error);
          if (existed)
            (void)session_manager_->subscribe_topic(topic, client_id_, previous_options);
          else
            (void)session_manager_->unsubscribe_topic(topic, client_id_);
          rollback_local();
          local_added = false;
          reason_code = ReasonCode::UnspecifiedError;
        }
      }

      reason_codes.push_back(reason_code);
      if (static_cast<ReasonCode>(granted.qos) == reason_code) {
        retained_grants.push_back(RetainedGrant{topic, granted, existed, std::move(matched)});
        LOG_DEBUG("Successfully subscribed client {}:{} to topic: {} with QoS: {}",
                  client_ip_.c_str(), client_port_, from_mqtt_string(topic), granted.qos);
      }
    }
  }

  if (MQ_SUCC(ret)) {
    ret = send_suback(packet->packet_id, reason_codes);
  }

  if (MQ_SUCC(ret) && session_manager_) {
    for (size_t i = 0; i < retained_grants.size(); ++i) {
      RetainedGrant& grant = retained_grants[i];
      (void)session_manager_->enqueue_retained_snapshot(client_id_, durable_epoch_, grant.options,
                                                        grant.existed, std::move(grant.matched));
    }
  }

  return ret;
}

int MQTTProtocolHandler::send_data_with_lock(const char* data, size_t size, int timeout_ms)
{
  return send_parts_with_lock(reinterpret_cast<const uint8_t*>(data), size, nullptr, 0, timeout_ms);
}

int MQTTProtocolHandler::send_parts_with_lock(const uint8_t* head, size_t head_size,
                                              const uint8_t* body, size_t body_size, int timeout_ms)
{
  int ret = MQ_SUCCESS;
  bool finished = false;
  if (!socket_ || !head || head_size == 0 || (body_size > 0 && !body) ||
      head_size + body_size > static_cast<size_t>(std::numeric_limits<int>::max())) {
    LOG_ERROR("Invalid parameters for send_parts_with_lock: socket={}, head={}, size={}+{}",
              socket_ ? "valid" : "null", head ? "valid" : "null", head_size, body_size);
    ret = MQ_ERR_INVALID_ARGS;
    finished = true;
  }

  const size_t size = head_size + body_size;
  const auto start_time = std::chrono::steady_clock::now();
  while (!finished) {
    bool expected = false;
    if (write_lock_acquired_.compare_exchange_weak(expected, true)) {
      const int result =
          socket_->send_parts(head, static_cast<int>(head_size), body, static_cast<int>(body_size));
      const bool blocked = socket_->take_send_blocked();
      finish_queue_send(result, blocked);

      write_lock_acquired_.store(false);
      write_lock_condition_.broadcast();

      // Skip MQ_ERR_SOCKET: the peer already left. PUBACK, retain replay,
      // and will delivery also reach this path and do not go through
      // process_send_task; disconnect is logged on the connection/teardown path.
      if (result != 0 && result != MQ_ERR_SOCKET) {
        LOG_ERROR("Failed to send data to client {}:{}, error: {}", client_ip_.c_str(),
                  client_port_, result);
      } else if (result == 0) {
        if (session_manager_) {
          session_manager_->note_bytes_sent(size);
        }
        LOG_DEBUG("Successfully sent {} bytes to client {}:{}", size, client_ip_.c_str(),
                  client_port_);
      }
      ret = result;
      finished = true;
    } else if (timeout_ms > 0) {
      const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
      const int64_t elapsed =
          std::chrono::duration_cast<std::chrono::milliseconds>(now - start_time).count();
      if (elapsed >= timeout_ms) {
        LOG_WARN("Failed to acquire write lock within {}ms for client {}:{}", timeout_ms,
                 client_ip_.c_str(), client_port_);
        ret = MQ_ERR_TIMEOUT;
        finished = true;
      } else {
        const int remaining_time = timeout_ms - static_cast<int>(elapsed);
        if (remaining_time > 0) {
          write_lock_condition_.wait(std::min(remaining_time, 100));
        }
      }
    } else {
      write_lock_condition_.wait(100);
    }
  }
  return ret;
}

int MQTTProtocolHandler::send_connack(ReasonCode reason_code, bool session_present)
{
  LOG_DEBUG("Sending CONNACK to client {}:{} (reason: 0x{:02x}, session_present: {})",
            client_ip_.c_str(), client_port_, static_cast<uint8_t>(reason_code), session_present);

  if (!socket_) {
    LOG_ERROR("Cannot send CONNACK: socket is null for client {}:{}", client_ip_.c_str(),
              client_port_);
    return MQ_ERR_SOCKET;
  }

  AllocatedPacket<ConnAckPacket> packet(allocator_);
  if (!packet) {
    LOG_ERROR("Failed to allocate CONNACK packet for client {}:{}", client_ip_.c_str(),
              client_port_);
    return MQ_ERR_MEMORY_ALLOC;
  }

  packet->type = PacketType::CONNACK;
  packet->reason_code = reason_code;
  packet->session_present = session_present;
  const bool persistence = session_manager_ && session_manager_->durable_store();
  apply_connack_capabilities(*packet, effective_limits(), negotiated_protocol_version_,
                             client_keep_alive_, client_requested_session_expiry_, persistence);
  if (durable_epoch_ && negotiated_protocol_version_ >= 5) {
    packet->properties.has_session_expiry_interval = true;
    packet->properties.session_expiry_interval = session_expiry_interval_;
    if (durable_gap_) {
      packet->properties.user_properties.emplace_back(
          to_mqtt_string("mqtts-overflow-from", allocator_),
          to_mqtt_string(std::to_string(durable_gap_), allocator_));
    }
  }

  int ret = send_within_client_limit(packet.get(), [&](Packet* raw, MQTTBuffer* buffer) {
    return parser_->serialize_connack(static_cast<ConnAckPacket*>(raw), *buffer);
  });
  if (ret != 0) {
    LOG_ERROR("Failed to send CONNACK packet to client {}:{}, error: {}", client_ip_.c_str(),
              client_port_, ret);
  } else {
    LOG_DEBUG("Successfully sent CONNACK packet to client {}:{} (size: {})", client_ip_.c_str(),
              client_port_, serialize_buffer_->size());
  }

  return ret;
}

int MQTTProtocolHandler::send_pubrec(uint16_t packet_id, ReasonCode reason_code)
{
  int ret = 0;
  if (!socket_) {
    ret = MQ_ERR_SOCKET;
  } else {
    AllocatedPacket<PubRecPacket> packet(allocator_);
    if (!packet) {
      ret = MQ_ERR_MEMORY_ALLOC;
    } else {
      packet->type = PacketType::PUBREC;
      packet->packet_id = packet_id;
      packet->reason_code = reason_code;
      ret = send_within_client_limit(packet.get(), [&](Packet* raw, MQTTBuffer* buffer) {
        return parser_->serialize_pubrec(static_cast<PubRecPacket*>(raw), *buffer);
      });
    }
  }
  return ret;
}

int MQTTProtocolHandler::send_pubrel(uint16_t packet_id, ReasonCode reason_code)
{
  int ret = 0;
  if (!socket_) {
    ret = MQ_ERR_SOCKET;
  } else {
    AllocatedPacket<PubRelPacket> packet(allocator_);
    if (!packet) {
      ret = MQ_ERR_MEMORY_ALLOC;
    } else {
      packet->type = PacketType::PUBREL;
      packet->packet_id = packet_id;
      packet->reason_code = reason_code;
      ret = send_within_client_limit(packet.get(), [&](Packet* raw, MQTTBuffer* buffer) {
        return parser_->serialize_pubrel(static_cast<PubRelPacket*>(raw), *buffer);
      });
    }
  }
  return ret;
}

int MQTTProtocolHandler::send_pubcomp(uint16_t packet_id, ReasonCode reason_code)
{
  int ret = 0;
  if (!socket_) {
    ret = MQ_ERR_SOCKET;
  } else {
    AllocatedPacket<PubCompPacket> packet(allocator_);
    if (!packet) {
      ret = MQ_ERR_MEMORY_ALLOC;
    } else {
      packet->type = PacketType::PUBCOMP;
      packet->packet_id = packet_id;
      packet->reason_code = reason_code;
      ret = send_within_client_limit(packet.get(), [&](Packet* raw, MQTTBuffer* buffer) {
        return parser_->serialize_pubcomp(static_cast<PubCompPacket*>(raw), *buffer);
      });
    }
  }
  return ret;
}

int MQTTProtocolHandler::send_unsuback(uint16_t packet_id,
                                       const std::vector<ReasonCode>& reason_codes)
{
  int ret = 0;
  if (!socket_) {
    ret = MQ_ERR_SOCKET;
  } else {
    AllocatedPacket<UnsubAckPacket> packet(allocator_);
    if (!packet) {
      ret = MQ_ERR_MEMORY_ALLOC;
    } else {
      packet->type = PacketType::UNSUBACK;
      packet->packet_id = packet_id;
      for (const ReasonCode& code : reason_codes) {
        packet->reason_codes.push_back(code);
      }
      ret = send_within_client_limit(packet.get(), [&](Packet* raw, MQTTBuffer* buffer) {
        return parser_->serialize_unsuback(static_cast<UnsubAckPacket*>(raw), *buffer);
      });
    }
  }
  return ret;
}

int MQTTProtocolHandler::send_disconnect(ReasonCode reason_code)
{
  int ret = 0;
  if (!socket_) {
    ret = MQ_ERR_SOCKET;
  } else {
    AllocatedPacket<DisconnectPacket> packet(allocator_);
    if (!packet) {
      ret = MQ_ERR_MEMORY_ALLOC;
    } else {
      packet->type = PacketType::DISCONNECT;
      packet->reason_code = reason_code;
      ret = send_within_client_limit(packet.get(), [&](Packet* raw, MQTTBuffer* buffer) {
        return parser_->serialize_disconnect(static_cast<DisconnectPacket*>(raw), *buffer);
      });
    }
  }
  return ret;
}

int MQTTProtocolHandler::send_auth(ReasonCode reason_code)
{
  int ret = 0;
  if (!socket_) {
    ret = MQ_ERR_SOCKET;
  } else {
    AllocatedPacket<AuthPacket> packet(allocator_);
    if (!packet) {
      ret = MQ_ERR_MEMORY_ALLOC;
    } else {
      packet->type = PacketType::AUTH;
      packet->reason_code = reason_code;
      ret = send_within_client_limit(packet.get(), [&](Packet* raw, MQTTBuffer* buffer) {
        return parser_->serialize_auth(static_cast<AuthPacket*>(raw), *buffer);
      });
    }
  }
  return ret;
}

int MQTTProtocolHandler::add_subscription(const MQTTString& topic,
                                          const SubscriptionOptions& options, bool* already_present)
{
  int ret = MQ_SUCCESS;

  if (from_mqtt_string(topic).empty()) {
    LOG_ERROR("Topic cannot be empty for subscription");
    ret = MQ_ERR_SUBSCRIBE_TOPIC;
  } else {
    try {
      bool present = false;
      for (LocalSubscription& current : subscriptions_) {
        if (current.filter == topic) {
          if (already_present && !present)
            *already_present = true;
          current.options = options;
          present = true;
        }
      }
      if (!present) {
        if (already_present)
          *already_present = false;
        subscriptions_.push_back(LocalSubscription(topic, options));
      }
      LOG_DEBUG("Added subscription for topic: {}", from_mqtt_string(topic));
    } catch (const std::exception& e) {
      LOG_ERROR("Failed to add subscription for topic {}: {}", from_mqtt_string(topic), e.what());
      ret = MQ_ERR_MEMORY_ALLOC;
    }
  }

  return ret;
}

int MQTTProtocolHandler::remove_subscription(const MQTTString& topic)
{
  int ret = MQ_SUCCESS;

  if (from_mqtt_string(topic).empty()) {
    LOG_ERROR("Topic cannot be empty for unsubscription");
    ret = MQ_ERR_SUBSCRIBE_TOPIC;
  } else {
    try {
      auto initial_size = subscriptions_.size();
      subscriptions_.erase(std::remove(subscriptions_.begin(), subscriptions_.end(), topic),
                           subscriptions_.end());
      auto final_size = subscriptions_.size();

      if (initial_size == final_size) {
        LOG_DEBUG("Topic '{}' was not found in subscriptions", from_mqtt_string(topic));
        ret = MQ_ERR_NOT_FOUND_V2;
      } else {
        LOG_DEBUG("Removed {} subscription(s) for topic: {}", initial_size - final_size,
                  from_mqtt_string(topic));
      }
    } catch (const std::exception& e) {
      LOG_ERROR("Failed to remove subscription for topic {}: {}", from_mqtt_string(topic),
                e.what());
      ret = MQ_ERR_INTERNAL;
    }
  }

  return ret;
}

int MQTTProtocolHandler::get_subscriptions(MQTTVector<MQTTString>& subscriptions) const
{
  int ret = MQ_SUCCESS;

  try {
    subscriptions.clear();
    for (const LocalSubscription& current : subscriptions_)
      subscriptions.push_back(current.filter);
  } catch (const std::exception& e) {
    LOG_ERROR("Failed to copy subscriptions: {}", e.what());
    ret = MQ_ERR_MEMORY_ALLOC;
  }

  return ret;
}

int MQTTProtocolHandler::send_suback(uint16_t packet_id,
                                     const std::vector<ReasonCode>& reason_codes)
{
  int ret = 0;
  if (!socket_) {
    ret = MQ_ERR_SOCKET;
  } else {
    AllocatedPacket<SubAckPacket> packet(allocator_);
    if (!packet) {
      ret = MQ_ERR_MEMORY_ALLOC;
    } else {
      packet->type = PacketType::SUBACK;
      packet->packet_id = packet_id;
      for (const ReasonCode& code : reason_codes) {
        packet->reason_codes.push_back(code);
      }
      ret = send_within_client_limit(packet.get(), [&](Packet* raw, MQTTBuffer* buffer) {
        return parser_->serialize_suback(static_cast<SubAckPacket*>(raw), *buffer);
      });
    }
  }
  return ret;
}

int MQTTProtocolHandler::send_puback(uint16_t packet_id, ReasonCode reason_code)
{
  LOG_DEBUG("Sending PUBACK to client {}:{} (packet_id: {}, reason: 0x{:02x})", client_ip_.c_str(),
            client_port_, packet_id, static_cast<uint8_t>(reason_code));

  if (!socket_) {
    LOG_ERROR("Cannot send PUBACK: socket is null for client {}:{}", client_ip_.c_str(),
              client_port_);
    return MQ_ERR_SOCKET;
  }

  AllocatedPacket<PubAckPacket> packet(allocator_);
  if (!packet) {
    LOG_ERROR("Failed to allocate PUBACK packet for client {}:{}", client_ip_.c_str(),
              client_port_);
    return MQ_ERR_MEMORY_ALLOC;
  }

  packet->type = PacketType::PUBACK;
  packet->packet_id = packet_id;
  packet->reason_code = reason_code;

  int ret = send_within_client_limit(packet.get(), [&](Packet* raw, MQTTBuffer* buffer) {
    return parser_->serialize_puback(static_cast<PubAckPacket*>(raw), *buffer);
  });
  if (ret != 0) {
    LOG_ERROR("Failed to send PUBACK packet to client {}:{}, error: {}", client_ip_.c_str(),
              client_port_, ret);
  } else {
    LOG_DEBUG("Successfully sent PUBACK packet to client {}:{} (size: {})", client_ip_.c_str(),
              client_port_, serialize_buffer_->size());
  }

  return ret;
}

int MQTTProtocolHandler::send_pingresp()
{
  int ret = 0;
  if (!socket_) {
    ret = MQ_ERR_SOCKET;
  } else {
    AllocatedPacket<PingRespPacket> packet(allocator_);
    if (!packet) {
      ret = MQ_ERR_MEMORY_ALLOC;
    } else {
      packet->type = PacketType::PINGRESP;
      ret = send_within_client_limit(packet.get(), [&](Packet* raw, MQTTBuffer* buffer) {
        return parser_->serialize_pingresp(static_cast<PingRespPacket*>(raw), *buffer);
      });
    }
  }
  return ret;
}

void MQTTProtocolHandler::release_will_properties()
{
  if (will_properties_) {
    will_properties_->~Properties();
    allocator_->deallocate(will_properties_, sizeof(Properties));
    will_properties_ = nullptr;
  }
}

int MQTTProtocolHandler::remember_will(const ConnectPacket* packet)
{
  release_will_properties();
  will_present_ = false;
  will_settled_ = false;
  will_discard_ = false;
  will_qos_ = 0;
  will_retain_ = false;
  will_delay_seconds_ = 0;
  will_topic_.clear();
  will_payload_.clear();
  if (!packet || !packet->flags.will_flag) {
    return MQ_SUCCESS;
  }
  try {
    will_topic_.assign(packet->will_topic.begin(), packet->will_topic.end());
    will_payload_.assign(packet->will_payload.begin(), packet->will_payload.end());
    void* memory = allocator_->allocate(sizeof(Properties));
    if (!memory) {
      return MQ_ERR_MEMORY_ALLOC;
    }
    will_properties_ = new (memory) Properties(packet->will_properties, allocator_);
    will_properties_->will_delay_interval = 0;
    will_qos_ = packet->flags.will_qos;
    will_retain_ = packet->flags.will_retain != 0;
    will_delay_seconds_ = packet->will_properties.will_delay_interval;
    will_present_ = true;
  } catch (const std::exception&) {
    release_will_properties();
    will_present_ = false;
    return MQ_ERR_MEMORY_ALLOC;
  }
  return MQ_SUCCESS;
}

WillBody MQTTProtocolHandler::snapshot_will() const
{
  WillBody body;
  body.topic = from_mqtt_string(will_topic_);
  body.payload.assign(will_payload_.begin(), will_payload_.end());
  body.qos = will_qos_;
  body.retain = will_retain_;
  body.delay_seconds = will_delay_seconds_;
  if (will_properties_) {
    body.payload_format = will_properties_->payload_format_indicator;
    body.has_message_expiry = will_properties_->has_message_expiry_interval;
    body.message_expiry = will_properties_->message_expiry_interval;
    body.content_type = from_mqtt_string(will_properties_->content_type);
    body.response_topic = from_mqtt_string(will_properties_->response_topic);
    body.correlation_data.assign(will_properties_->correlation_data.begin(),
                                 will_properties_->correlation_data.end());
    for (size_t i = 0; i < will_properties_->user_properties.size(); ++i) {
      body.user_properties.push_back(
          std::make_pair(from_mqtt_string(will_properties_->user_properties[i].first),
                         from_mqtt_string(will_properties_->user_properties[i].second)));
    }
  }
  return body;
}

void MQTTProtocolHandler::dispose_will()
{
  if (!(!will_present_ || will_settled_)) {
    will_settled_ = true;
    if (!(will_discard_ || !session_manager_ || client_id_.empty())) {
      const WillBody body = snapshot_will();
      const std::string client_id = from_mqtt_string(client_id_);
      const bool persistent = session_manager_->durable_store() != nullptr;
      const uint32_t delay =
          effective_will_delay_seconds(persistent, body.delay_seconds, session_expiry_interval_);
      // 立即遗嘱也只入队。授权在所属线程的发布协程里做，接管不用等那次远程授权。
      std::unique_ptr<WillScheduler::Entry> entry(new WillScheduler::Entry());
      entry->client_id = client_id;
      entry->forward_id = client_id;
      entry->due = delay == 0 ? std::chrono::steady_clock::now()
                              : std::chrono::steady_clock::now() + std::chrono::seconds(delay);
      entry->owner = std::this_thread::get_id();
      entry->body = body;
      if (current_auth_context_ && !copy_auth_context(*current_auth_context_, entry->auth)) {
        LOG_WARN("Failed to copy auth context for delayed will of {}", client_id);
        session_manager_->note_will_rejected();
      } else {
        session_manager_->will_scheduler().schedule(std::move(entry));
        LOG_INFO("Scheduled will for {} in {} seconds", client_id, delay);
      }
    }
  }
}

void MQTTProtocolHandler::cleanup_session_registration(const char* context)
{
  durable_running_ = false;
  // The pump only writes. SHUT_WR wakes a blocked send. SHUT_RD marks the
  // socket read-shutdown, so the next recv returns 0 after the bytes already
  // queued and drain_and_close closes before later segments or the peer FIN.
  if (socket_ && socket_->graceful_close_pending()) {
    const int fd = socket_->get_fd();
    if (fd >= 0) {
      ::shutdown(fd, SHUT_WR);
    }
  } else if (socket_) {
    socket_->close();
  }
  while (durable_task_.is_valid() && !durable_task_.is_finished())
    runtime::current_runtime().wait(-1, 0, 5);
  durable_task_.release();
  // 认证上下文和订阅都还在。遗嘱只入队，授权留给所属线程，接管不必等待。
  dispose_will();
  if (durable_epoch_ && session_manager_ && session_manager_->durable_store()) {
    session_manager_->durable_store()->disconnect(from_mqtt_string(client_id_), durable_epoch_);
    durable_epoch_ = 0;
  }
  if (connected_ && session_manager_ && !client_id_.empty()) {
    // 通知路由器客户端断开连接
    MQTTString disconnect_reason(context ? context : "normal disconnect",
                                 MQTTStrAllocator(allocator_));
    int router_ret =
        session_manager_->notify_router_client_disconnect(client_id_, disconnect_reason);
    if (router_ret != MQ_SUCCESS) {
      LOG_DEBUG("Failed to notify router about client disconnect: {}, error: {}",
                from_mqtt_string(client_id_), router_ret);
    } else {
      LOG_DEBUG("Successfully notified router about client disconnect: {}",
                from_mqtt_string(client_id_));
    }

    // An older socket must not remove a replacement connection's registration.
    auto* owner = session_manager_->find_client_manager(client_id_);
    auto* local = session_manager_->get_thread_manager();
    bool local_ours = false;
    if (local) {
      auto reference = local->get_safe_handler(client_id_);
      local_ours = reference.get() == this;
    }
    bool ours = owner == local && local_ours;
    if (ours)
      session_manager_->unsubscribe_all_topics(client_id_);
    int ret = ours ? session_manager_->unregister_session(client_id_) : MQ_SUCCESS;
    // A replacement on another event thread still leaves our old local entry.
    // Remove it before this handler is freed, without touching the new index.
    if (!ours && local_ours)
      ret = local->unregister_handler(client_id_);
    if (ret != 0) {
      LOG_WARN("Failed to unregister session for client {} {}, error: {}",
               from_mqtt_string(client_id_), context ? context : "", ret);
    } else {
      LOG_DEBUG("Client {} unregistered from session manager {}", from_mqtt_string(client_id_),
                context ? context : "");
    }
    connected_ = false;
  }
  cleanup_finished_ = true;
  signal_takeover_done();
}

int MQTTProtocolHandler::register_session_with_manager()
{
  if (!session_manager_) {
    LOG_WARN("Session manager not available for client {}", from_mqtt_string(client_id_));
    return MQ_SUCCESS;  // Not an error, just no session manager
  }

  if (client_id_.empty()) {
    LOG_ERROR("Cannot register session: client ID is empty");
    return MQ_ERR_CONNECT_CLIENT_ID;
  }

  int ret = session_manager_->register_session(client_id_, this);
  if (ret == MQ_ERR_TIMEOUT_V2) {
    LOG_WARN("Session takeover of {} timed out", from_mqtt_string(client_id_));
    return ret;
  }
  if (ret != 0) {
    LOG_ERROR("Failed to register session for client {}, error: {}", from_mqtt_string(client_id_),
              ret);
    return MQ_ERR_SESSION_REGISTER;
  }

  LOG_DEBUG("Client {} successfully registered with session manager", from_mqtt_string(client_id_));
  return MQ_SUCCESS;
}

int MQTTProtocolHandler::close_for_memory_budget()
{
  LOG_WARN("Client {}:{} exceeded its {} byte memory budget, closing", client_ip_.c_str(),
           client_port_, allocator_->get_memory_limit());
  try {
    return close_for_flow(ReasonCode::QuotaExceeded, MQ_ERR_MEMORY_ALLOC);
  } catch (const std::bad_alloc&) {
    if (socket_) {
      socket_->close();
    }
    return MQ_ERR_MEMORY_ALLOC;
  }
}

int MQTTProtocolHandler::send_publish(const MQTTString& topic, const MQTTByteVector& payload,
                                      uint8_t qos, bool retain, bool dup,
                                      const Properties& properties,
                                      std::shared_ptr<auth::AuthorizationRequest>* pending)
{
  int ret;
  try {
    ret = deliver_publish(topic, payload, qos, retain, dup, properties, pending);
  } catch (const std::bad_alloc&) {
    ret = MQ_ERR_MEMORY_ALLOC;
  }
  if (ret == MQ_ERR_MEMORY_ALLOC) {
    return close_for_memory_budget();
  }
  return ret;
}

int MQTTProtocolHandler::deliver_publish(const MQTTString& topic, const MQTTByteVector& payload,
                                         uint8_t qos, bool retain, bool dup,
                                         const Properties& properties,
                                         std::shared_ptr<auth::AuthorizationRequest>* pending)
{
  LOG_DEBUG("Sending PUBLISH to client {}:{} (topic: {}, qos: {}, retain: {}, dup: {})",
            client_ip_.c_str(), client_port_, from_mqtt_string(topic), qos, retain, dup);

  // A persistent connection has exactly one Packet ID owner. Alternate live
  // paths (including cluster forwarding) must never allocate an ID that a
  // PUBACK could incorrectly apply to its durable queue.
  if (durable_epoch_ && qos > 0)
    return MQ_ERR_PUBLISH_QOS;

  // Recheck an existing subscription before delivery. A revoked account or
  // removed group member must not keep receiving through a stale subscription.
  if (auth_manager_) {
    auth::AuthResult allowed = auth::AuthResult::ACCESS_DENIED;
    if (current_auth_context_) {
      if (pending)
        auth_manager_->check_delivery(*current_auth_context_, topic, *pending, allowed);
      else
        auth_manager_->check_topic_access(*current_auth_context_, topic, auth::Permission::READ,
                                          allowed);
    }
    if (allowed == auth::AuthResult::PENDING)
      return MQ_ERR_AUTH_PENDING;
    if (allowed != auth::AuthResult::SUCCESS)
      return MQ_ERR_CONNECT_NOT_AUTHORIZED;
  }

  // The payload is never copied into the receiver's budget: only the header is
  // serialized locally and the payload is written straight from the shared content.
  MQTTBuffer header(allocator_);
  const Properties* outbound = &properties;
  Properties trimmed(allocator_);

  // 报文标识符的具体取值不改变包长，先用占位符量出线上大小。
  int ret = parser_->serialize_publish_header(topic, qos, retain, dup, qos > 0 ? 1 : 0, *outbound,
                                              payload.size(), header);
  if (ret != 0 && ret != MQ_ERR_PACKET_TOO_LARGE) {
    LOG_ERROR("Failed to serialize PUBLISH packet for client {}:{}, error: {}", client_ip_.c_str(),
              client_port_, ret);
    return ret;
  }
  size_t wire_size = header.size() + payload.size();
  if (ret == 0 && outbound_exceeds_client_maximum(wire_size)) {
    trimmed = properties;
    omit_optional_outbound_properties(trimmed);
    outbound = &trimmed;
    ret = parser_->serialize_publish_header(topic, qos, retain, dup, qos > 0 ? 1 : 0, *outbound,
                                            payload.size(), header);
    if (ret != 0 && ret != MQ_ERR_PACKET_TOO_LARGE) {
      return ret;
    }
    wire_size = header.size() + payload.size();
  }

  if (ret == MQ_ERR_PACKET_TOO_LARGE || outbound_exceeds_client_maximum(wire_size) ||
      wire_size > maximum_packet_size_) {
    if (session_manager_) {
      session_manager_->note_outbound_packet_size_drop();
    }
    LOG_DEBUG("Dropping outbound PUBLISH of {} bytes for client {}:{}, client maximum is {}",
              wire_size, client_ip_.c_str(), client_port_, maximum_packet_size_);
    return MQ_ERR_PACKET_DROPPED;
  }

  uint16_t allocated_id = 0;
  if (qos > 0) {
    sync_server_flow_limits();
    if (flow_.outbound_window_full()) {
      return MQ_ERR_INFLIGHT_WINDOW;
    }
    const ConnectionFlow::Allocation allocated = allocate_outbound_packet_id(qos);
    if (allocated.status == ConnectionFlow::AllocateStatus::Quota) {
      return close_for_flow(ReasonCode::QuotaExceeded, MQ_ERR_FLOW_CLOSED);
    }
    if (allocated.status != ConnectionFlow::AllocateStatus::Ready) {
      return MQ_ERR_INFLIGHT_WINDOW;
    }
    allocated_id = allocated.id;
    ret = parser_->serialize_publish_header(topic, qos, retain, dup, allocated_id, *outbound,
                                            payload.size(), header);
    if (ret != 0) {
      release_outbound_packet_id(allocated_id);
      LOG_ERROR("Failed to serialize PUBLISH packet for client {}:{}, error: {}",
                client_ip_.c_str(), client_port_, ret);
      return ret;
    }
  }

  ret = transmit_parts(header.data(), header.size(), payload.data(), payload.size());
  if (ret != 0) {
    if (allocated_id) {
      release_outbound_packet_id(allocated_id);
    }
    // Skip MQ_ERR_SOCKET: same as send_parts_with_lock. This path is also
    // used for retain replay and will delivery, which do not go through
    // process_send_task; disconnect is logged on the connection/teardown path.
    if (ret != MQ_ERR_SOCKET) {
      LOG_ERROR("Failed to send PUBLISH packet to client {}:{}, error: {}", client_ip_.c_str(),
                client_port_, ret);
    }
  } else {
    if (session_manager_) {
      session_manager_->note_publish_sent(payload.size());
    }
    LOG_DEBUG("Successfully sent PUBLISH packet to client {}:{} (size: {}, packet_id: {})",
              client_ip_.c_str(), client_port_, wire_size, allocated_id);
  }

  return ret;
}

int MQTTProtocolHandler::send_publish(const PublishPacket& packet)
{
  return send_publish(packet.topic_name, packet.payload, packet.qos, packet.retain, packet.dup,
                      packet.properties);
}

int MQTTProtocolHandler::try_send_publish_qos0(const MQTTString& topic,
                                               const MQTTByteVector& payload, bool retain,
                                               const Properties& properties)
{
  int ret = MQ_SUCCESS;
  if (!supports_direct_qos0()) {
    ret = MQ_ERR_SOCKET_TIMEOUT;
  } else if (auth_manager_) {
    auth::AuthResult allowed = auth::AuthResult::ACCESS_DENIED;
    if (current_auth_context_) {
      auth_manager_->check_topic_access(*current_auth_context_, topic, auth::Permission::READ,
                                        allowed);
    }
    if (allowed == auth::AuthResult::PENDING) {
      ret = MQ_ERR_AUTH_PENDING;
    } else if (allowed != auth::AuthResult::SUCCESS) {
      ret = MQ_ERR_CONNECT_NOT_AUTHORIZED;
    }
  }
  if (MQ_SUCC(ret) && (!socket_ || !parser_)) {
    ret = MQ_ERR_SOCKET;
  }
  if (MQ_SUCC(ret) && qos0_header_ == NULL) {
    ret = MQ_ERR_MEMORY_ALLOC;
  }
  if (MQ_SUCC(ret)) {
    bool expected = false;
    if (!write_lock_acquired_.compare_exchange_strong(expected, true)) {
      ret = MQ_ERR_SOCKET_TIMEOUT;
    } else {
      struct WriteLockReleaseGuard
      {
        std::atomic<bool>* acquired_;
        CoroCondition* condition_;
        WriteLockReleaseGuard(std::atomic<bool>* acquired, CoroCondition* condition)
            : acquired_(acquired), condition_(condition)
        {
        }
        ~WriteLockReleaseGuard()
        {
          acquired_->store(false);
          condition_->broadcast();
        }
        WriteLockReleaseGuard(const WriteLockReleaseGuard&) = delete;
        WriteLockReleaseGuard& operator=(const WriteLockReleaseGuard&) = delete;
      };
      WriteLockReleaseGuard write_lock_guard(&write_lock_acquired_, &write_lock_condition_);
      try {
        const Properties* outbound = &properties;
        qos0_header_->clear();
        ret = parser_->serialize_publish_header(topic, 0, retain, false, 0, *outbound,
                                                payload.size(), *qos0_header_);
        if (ret != 0 && ret != MQ_ERR_PACKET_TOO_LARGE) {
          LOG_ERROR("Failed to serialize PUBLISH packet for client {}:{}, error: {}",
                    client_ip_.c_str(), client_port_, ret);
        }
        size_t wire_size = qos0_header_->size() + payload.size();
        if (MQ_SUCC(ret) && outbound_exceeds_client_maximum(wire_size)) {
          Properties trimmed(allocator_);
          trimmed = properties;
          omit_optional_outbound_properties(trimmed);
          outbound = &trimmed;
          ret = parser_->serialize_publish_header(topic, 0, retain, false, 0, *outbound,
                                                  payload.size(), *qos0_header_);
          wire_size = qos0_header_->size() + payload.size();
        }
        if (ret == MQ_ERR_PACKET_TOO_LARGE || outbound_exceeds_client_maximum(wire_size) ||
            wire_size > maximum_packet_size_) {
          if (session_manager_) {
            session_manager_->note_outbound_packet_size_drop();
          }
          ret = MQ_ERR_PACKET_DROPPED;
        } else if (MQ_SUCC(ret)) {
          const int result =
              socket_->try_send_parts(qos0_header_->data(), static_cast<int>(qos0_header_->size()),
                                      payload.data(), static_cast<int>(payload.size()));
          const bool blocked = socket_->take_send_blocked();
          finish_queue_send(result, blocked);
          if (result == 0) {
            if (session_manager_) {
              session_manager_->note_bytes_sent(wire_size);
              session_manager_->note_publish_sent(payload.size());
            }
          }
          ret = result;
        }
      } catch (const std::bad_alloc&) {
        ret = MQ_ERR_MEMORY_ALLOC;
      }
    }
  }
  if (ret == MQ_ERR_MEMORY_ALLOC) {
    ret = close_for_memory_budget();
  }
  return ret;
}

void MQTTProtocolHandler::pump_durable()
{
  runtime::current_runtime().enable_async_syscalls();
  auto* store = session_manager_->durable_store();
  int64_t cursor = 0;
  uint64_t observed = 0;
  bool fetch_again = true;
  try {
    while (durable_running_ && connected_ && socket_ && socket_->is_connected()) {
      uint64_t revision = durable_revision_ ? durable_revision_->load() : 0;
      if (!fetch_again && revision == observed) {
        if (durable_revision_)
          durable_revision_->wait(observed, 100);
        continue;
      }
      observed = revision;
      fetch_again = false;
      auto batch =
          store->fetch(from_mqtt_string(client_id_), durable_epoch_, cursor, receive_maximum_);
      if (!batch.ok) {
        if (batch.stale) {
          socket_->close();
          break;
        }
        runtime::current_runtime().wait(-1, 0, 10);
        fetch_again = true;
        continue;
      }
      if (batch.overflow_sequence && batch.overflow_sequence != durable_gap_) {
        if (negotiated_protocol_version_ >= 5)
          (void)send_disconnect(ReasonCode::QuotaExceeded);
        socket_->close();
        break;
      }
      // Fetch bounds wire bytes globally. Decode with a separate, proportional
      // budget so a publisher cannot exhaust the receiver's small client pool.
      size_t wire_bytes = 0;
      for (const auto& delivery : batch.deliveries)
        wire_bytes += delivery.wire.size();
      MQTTAllocator delivery_allocator("durable_delivery", MQTTMemoryTag::MEM_TAG_SESSION_MANAGER,
                                       wire_bytes * 16 + 65536);
      auto cleanup = [&](PublishPacket* p) {
        if (p) {
          p->~PublishPacket();
          delivery_allocator.deallocate(p, sizeof(PublishPacket));
        }
      };
      using OwnedPublish = std::unique_ptr<PublishPacket, decltype(cleanup)>;
      std::vector<OwnedPublish> packets;
      std::vector<std::shared_ptr<auth::AuthorizationRequest>> authorizations(
          batch.deliveries.size());
      std::vector<auth::AuthResult> decisions(batch.deliveries.size(), auth::AuthResult::SUCCESS);
      // Queue the bounded batch before awaiting any one decision. Remote auth
      // workers can coalesce these into BatchAuthorize without reordering sends.
      for (size_t i = 0; i < batch.deliveries.size(); ++i) {
        const auto& wire = batch.deliveries[i].wire;
        MQTTParser decoder(&delivery_allocator);
        decoder.set_protocol_version_hint(5);
        Packet* raw = nullptr;
        int parsed = wire.empty() || (uint8_t(wire[0]) >> 4) != 3
                         ? MQ_ERR_PACKET_INVALID
                         : decoder.parse_packet(reinterpret_cast<const uint8_t*>(wire.data()),
                                                wire.size(), &raw);
        packets.emplace_back(parsed == MQ_SUCCESS ? static_cast<PublishPacket*>(raw) : nullptr,
                             cleanup);
        if (packets.back() && auth_manager_) {
          decisions[i] = auth::AuthResult::ACCESS_DENIED;
          if (current_auth_context_)
            auth_manager_->check_delivery(*current_auth_context_, packets.back()->topic_name,
                                          authorizations[i], decisions[i]);
        }
      }
      for (size_t i = 0; i < batch.deliveries.size(); ++i) {
        const auto& delivery = batch.deliveries[i];
        if (!durable_running_)
          break;
        auto* packet = packets[i].get();
        auto discard = [&](DurableStore::DiscardReason reason) {
          auto removed = store->discard(from_mqtt_string(client_id_), durable_epoch_,
                                        delivery.packet_id, reason);
          fetch_again = true;
          if (removed.ok)
            cursor = delivery.sequence;
          return removed;
        };
        if (!packet) {
          if (!discard(DurableStore::DiscardReason::Malformed).ok)
            break;
          continue;
        }
        while (decisions[i] == auth::AuthResult::PENDING && durable_running_ &&
               socket_->is_connected()) {
          runtime::current_runtime().wait(-1, 0, 1);
          auth_manager_->check_delivery(*current_auth_context_, packet->topic_name,
                                        authorizations[i], decisions[i]);
        }
        if (!durable_running_ || !socket_->is_connected())
          break;
        auto allowed = decisions[i];
        if (allowed != auth::AuthResult::SUCCESS) {
          if (allowed == auth::AuthResult::ACCESS_DENIED ||
              allowed == auth::AuthResult::TOPIC_ACCESS_DENIED ||
              allowed == auth::AuthResult::INVALID_CREDENTIALS ||
              allowed == auth::AuthResult::USER_NOT_FOUND) {
            if (!discard(DurableStore::DiscardReason::NotAuthorized).ok)
              break;
            continue;
          }
          // Transport failures, throttling and invalidated in-flight decisions
          // do not revoke an existing message. Retry after a bounded pause.
          runtime::current_runtime().wait(-1, 0, 250);
          fetch_again = true;
          break;
        }
        // Expiry only removes messages whose delivery has not started. An
        // unacknowledged QoS 1 packet keeps its identity until PUBACK, including
        // after reconnect. Recovery treats assigned IDs conservatively as sent.
        if (!delivery.dup && delivery.expires && delivery.expires <= DurableStore::now_ms()) {
          auto ack =
              store->acknowledge(from_mqtt_string(client_id_), durable_epoch_, delivery.packet_id);
          if (ack.ok)
            cursor = delivery.sequence;
          fetch_again = true;
          continue;
        }
        packet->packet_id = delivery.packet_id;
        packet->qos = 1;
        packet->dup = delivery.dup;
        if (delivery.expires)
          packet->properties.message_expiry_interval = uint32_t(
              std::max<int64_t>(0, (delivery.expires - DurableStore::now_ms() + 999) / 1000));
        MQTTParser encoder(&delivery_allocator);
        encoder.set_protocol_version_hint(negotiated_protocol_version_);
        MQTTBuffer output(&delivery_allocator);
        const uint64_t payload_bytes = packet->payload.size();
        int ret = encoder.serialize_publish(packet, output);
        packets[i].reset();
        if (MQ_FAIL(ret)) {
          if (!discard(DurableStore::DiscardReason::Malformed).ok)
            break;
          continue;
        }
        if (output.size() > maximum_packet_size_) {
          const auto removed = discard(DurableStore::DiscardReason::PacketTooLarge);
          if (removed.ok && removed.present && session_manager_)
            session_manager_->note_outbound_packet_size_drop();
          if (!removed.ok)
            break;
          continue;
        }
        if (!store
                 ->begin_delivery(from_mqtt_string(client_id_), durable_epoch_, delivery.sequence,
                                  delivery.packet_id)
                 .ok) {
          socket_->close();
          durable_running_ = false;
          break;
        }
        if (send_data_with_lock(reinterpret_cast<const char*>(output.data()), output.size()) !=
            MQ_SUCCESS) {
          socket_->close();
          durable_running_ = false;
          break;
        }
        if (session_manager_) {
          session_manager_->note_publish_sent(payload_bytes);
        }
        cursor = delivery.sequence;
        fetch_again = true;
      }
      // Yield between bounded batches even when every socket write is immediate.
      runtime::current_runtime().wait(-1, 0, 1);
    }
  } catch (const std::exception& error) {
    LOG_ERROR("Persistent delivery failed: {}", error.what());
    if (socket_)
      socket_->close();
  }
  durable_running_ = false;
}

}  // namespace mqtt
