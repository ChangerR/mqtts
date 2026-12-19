#pragma once

#include <poll.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>
#include "logger.h"
#include "mqtt_allocator.h"
#include "mqtt_auth_interface.h"
#include "mqtt_buffer.h"
#include "mqtt_config.h"
#include "mqtt_connection_watch.h"
#include "mqtt_coroutine_utils.h"
#include "mqtt_define.h"
#include "mqtt_durable_store.h"
#include "mqtt_flow_control.h"
#include "mqtt_message_queue.h"
#include "mqtt_packet.h"
#include "mqtt_parser.h"
#include "mqtt_runtime.h"
#include "mqtt_socket.h"
#include "mqtt_stl_allocator.h"
#include "mqtt_takeover.h"
#include "mqtt_topic_alias.h"
#include "mqtt_will.h"

namespace mqtt {

// 在 [data, data+len) 里识别一个 MQTT 包。
// MQ_SUCCESS 且 packet_size > 0：完整包。packet_size == 0：字节不够（Remaining Length
// 尚未解出时 header_size 为 0；已解出则 header_size 与 remaining_length 仍有效）。
// MQ_ERR_PACKET_TOO_LARGE：Remaining Length 已解出，且 header + remaining 超过 limit。
// MQ_ERR_PACKET_INVALID：Remaining Length 的第 4 个字节仍带续位。
int frame_packet(const uint8_t* data, size_t len, size_t limit, size_t& packet_size,
                 size_t& header_size, uint32_t& remaining_length);

// Cooperative scheduling for live (non-durable) fanout on a libco event thread.
// process_loop yields every kProcessLoopYieldEveryPackets complete packets so
// send-worker coroutines and eventloop_callback can run when a publisher socket
// stays readable (recv only yields on EAGAIN). eventloop_callback then drains
// up to kEventLoopPendingDrainBatch pending messages, and stops early when the
// destination send-worker has no free slots (one subscriber hashes to one
// worker of size 1000; over-submit used to fail submit_task and copy the whole
// pending queue under queue_mutex_). Four publishers can each process 8 packets
// before yielding (32 enqueues per turn); 512 is an upper bound with headroom
// so the 10000-deep pending queue is not refilled before workers run. Chosen
// from loopback QoS1 64-byte multi-publisher saturation at 357ed27: 4x4 / 10x1
// delivery recovered from ~0-260 msg/s to ~14k-59k msg/s.
constexpr int kProcessLoopYieldEveryPackets = 8;
constexpr int kEventLoopPendingDrainBatch = 512;

// 前向声明
class GlobalSessionManager;
struct FanoutResult;

class MQTTProtocolHandler
{
 public:
  MQTTProtocolHandler(MQTTAllocator* allocator);
  virtual ~MQTTProtocolHandler();

  // Initialize handler with socket
  int init(MQTTSocket* socket, const std::string& client_ip, int client_port);

  // Main processing loop
  int process();
  // 尚未解析、已经从套接字读进 buffer_ 的字节。超大包在这里停下，排空日志要把它们算进去。
  size_t unread_buffered_bytes() const;

  // Session manager integration
  void set_session_manager(GlobalSessionManager* session_manager)
  {
    session_manager_ = session_manager;
  }
  GlobalSessionManager* get_session_manager() const { return session_manager_; }

  // Authentication manager integration
  void set_auth_manager(auth::AuthManager* auth_manager) { auth_manager_ = auth_manager; }
  auth::AuthManager* get_auth_manager() const { return auth_manager_; }

  // 启动时冻结的只读限额。空指针表示使用 ProtocolLimits 默认值。
  void set_protocol_limits(const ProtocolLimits* limits)
  {
    protocol_limits_ = limits;
    if (limits) {
      allow_mqtt3x_ = limits->allow_mqtt3x;
    }
    sync_server_flow_limits();
  }
  const ProtocolLimits& effective_limits() const;
  bool is_mqtt3x_allowed() const { return allow_mqtt3x_; }

  void set_queue_budget(const std::shared_ptr<SessionQueueBudget>& budget)
  {
    queue_budget_ = budget;
    if (socket_) {
      socket_->set_send_block_hook(budget ? &MQTTProtocolHandler::note_queue_stall : NULL,
                                   budget.get());
    }
  }

  void set_connection_established(std::chrono::steady_clock::time_point when)
  {
    established_ = when;
    established_set_ = true;
  }

  // 由旧连接所在事件线程的事件循环回调调用。只打标记并唤醒读协程，不在回调里发送。
  virtual void request_session_takeover(const std::shared_ptr<SessionTakeoverGate>& gate);

  // Packet handlers
  int handle_connect(const ConnectPacket* packet);
  int handle_connack(const ConnAckPacket* packet);
  int handle_publish(PublishPacket* packet);
  // close_connection 为 true 时不发确认，由调用方关闭连接。
  ReasonCode decide_publish_ack(int forward_ret, const FanoutResult& fanout, uint8_t qos,
                                bool& close_connection) const;
  // 认证之前解析入站别名。成功时主题已替换，topic_alias 已清零。
  // 失败时不关闭连接，由 TCP 和 WebSocket 各自发送 DISCONNECT。
  InboundTopicAliases::Result apply_inbound_topic_alias(PublishPacket* packet);
  int handle_puback(const PubAckPacket* packet);
  int handle_pubrec(const PubRecPacket* packet);
  int handle_pubrel(const PubRelPacket* packet);
  int handle_pubcomp(const PubCompPacket* packet);
  int handle_subscribe(const SubscribePacket* packet);
  int handle_suback(const SubAckPacket* packet);
  int handle_unsubscribe(const UnsubscribePacket* packet);
  int handle_unsuback(const UnsubAckPacket* packet);
  int handle_pingreq();
  int handle_pingresp();
  int handle_disconnect(const DisconnectPacket* packet);
  int handle_auth(const AuthPacket* packet);

  // Response senders
  int send_connack(ReasonCode reason_code, bool session_present = false);
  int send_puback(uint16_t packet_id, ReasonCode reason_code);
  int send_pubrec(uint16_t packet_id, ReasonCode reason_code);
  int send_pubrel(uint16_t packet_id, ReasonCode reason_code);
  int send_pubcomp(uint16_t packet_id, ReasonCode reason_code);
  int send_suback(uint16_t packet_id, const std::vector<ReasonCode>& reason_codes);
  int send_unsuback(uint16_t packet_id, const std::vector<ReasonCode>& reason_codes);
  int send_pingresp();
  int send_disconnect(ReasonCode reason_code);
  int send_auth(ReasonCode reason_code);

  // Publish message sender
  virtual int send_publish(const MQTTString& topic, const MQTTByteVector& payload, uint8_t qos = 0,
                           bool retain = false, bool dup = false,
                           const Properties& properties = Properties(),
                           std::shared_ptr<auth::AuthorizationRequest>* pending = nullptr);
  virtual int send_publish(const PublishPacket& packet);
  // 同线程 QoS0：套接字立刻能写下整包就直接发，否则返回 MQ_ERR_SOCKET_TIMEOUT，调用方再入队。
  // WebSocket 要走桥接封装；在线授权要走可延期的 check_delivery。这两种情况返回 false。
  virtual bool supports_direct_qos0() const { return auth_manager_ == NULL; }
  int try_send_publish_qos0(const MQTTString& topic, const MQTTByteVector& payload, bool retain,
                            const Properties& properties);
  // Sends DISCONNECT 0x97 when negotiated and closes; the connection cannot keep
  // its delivery guarantees once its memory budget is exhausted.
  int close_for_memory_budget();

  // Session management
  virtual bool is_connected() const { return connected_; }
  void set_client_id(const MQTTString& client_id) { client_id_ = client_id; }
  const MQTTString& get_client_id() const { return client_id_; }
  uint16_t get_next_packet_id();

  // 客户端在 CONNECT 里声明的接收窗口和最大报文。所有会话都记录，不只是持久化会话。
  void observe_client_flow(uint8_t protocol_version, uint16_t receive_maximum,
                           uint32_t maximum_packet_size);
  bool outbound_exceeds_client_maximum(size_t bytes) const;
  static void omit_optional_outbound_properties(Properties& properties);
  uint8_t granted_qos_limit() const;
  ConnectionFlow::Qos2Admit admit_inbound_qos2(uint16_t packet_id);
  void release_inbound_qos2(uint16_t packet_id);
  void release_outbound_packet_id(uint16_t packet_id);
  ConnectionFlow::AckDisposition classify_outbound_ack(uint16_t packet_id,
                                                       ConnectionFlow::AckKind kind) const
  {
    return flow_.classify_outbound_ack(packet_id, kind);
  }
  void mark_outbound_awaiting_pubcomp(uint16_t packet_id)
  {
    flow_.mark_awaiting_pubcomp(packet_id);
  }
  bool outbound_packet_id_inflight(uint16_t packet_id) const
  {
    return flow_.outbound_holds(packet_id);
  }

  // Topic subscription management. already_present is set when the filter was
  // already on this connection; P0-7 Retain Handling needs that fact.
  int add_subscription(const MQTTString& topic,
                       const SubscriptionOptions& options = SubscriptionOptions(),
                       bool* already_present = nullptr);
  int remove_subscription(const MQTTString& topic);
  int get_subscriptions(MQTTVector<MQTTString>& subscriptions) const;

 private:
  // Buffer management
  int prepare_read_space(size_t needed_total);
  int fill_read_buffer();
  int parse_packet(size_t packet_size);
  int process_loop();
  int deliver_publish(const MQTTString& topic, const MQTTByteVector& payload, uint8_t qos,
                      bool retain, bool dup, const Properties& properties,
                      std::shared_ptr<auth::AuthorizationRequest>* pending);
  void release_grown_read_buffer();

  // 统一的协程安全写入函数，timeout_ms控制锁等待时间
  int send_data_with_lock(const char* data, size_t size, int timeout_ms = 5000);
  // Writes head and body back to back under one write lock.
  int send_parts_with_lock(const uint8_t* head, size_t head_size, const uint8_t* body,
                           size_t body_size, int timeout_ms = 5000);

  // 仅属主线程访问。未解析数据是 [read_begin_, read_end_)。
  char* buffer_;
  size_t current_buffer_size_;
  size_t read_begin_;
  size_t read_end_;

  uint8_t packet_type_;
  uint32_t remaining_length_;
  size_t header_size_;

  // Session state
  MQTTSocket* socket_;
  MQTTString client_ip_;
  int client_port_;
  MQTTString client_id_;
  bool connected_;
  uint64_t durable_epoch_ = 0;
  int64_t durable_gap_ = 0;
  bool durable_running_ = false;
  runtime::TaskHandle durable_task_;
  std::shared_ptr<DurableStore::Signal> durable_revision_;
  void pump_durable();
  ConnectionFlow flow_;

  struct LocalSubscription
  {
    MQTTString filter;
    SubscriptionOptions options;
    LocalSubscription(const MQTTString& topic, const SubscriptionOptions& requested)
        : filter(topic), options(requested)
    {
    }
    bool operator==(const MQTTString& topic) const { return filter == topic; }
  };
  // Topic subscriptions. Options are mirrored into the durable subscription record.
  MQTTVector<LocalSubscription> subscriptions_;

  // Memory management
  MQTTAllocator* allocator_;
  InboundTopicAliases inbound_aliases_;
  bool will_present_ = false;
  bool will_settled_ = false;
  bool will_discard_ = false;
  // 仅属主线程访问。收到 DISCONNECT 包之后，读侧关闭不再按异常打日志。
  bool disconnect_received_ = false;
  uint8_t will_qos_ = 0;
  bool will_retain_ = false;
  uint32_t will_delay_seconds_ = 0;
  MQTTString will_topic_;
  MQTTByteVector will_payload_;
  Properties* will_properties_ = nullptr;
  MQTTParser* parser_;

  // MQTT 5.0 session state
  Properties session_properties_;
  uint32_t session_expiry_interval_;
  uint16_t receive_maximum_;
  uint32_t maximum_packet_size_;
  uint16_t topic_alias_maximum_;
  bool request_response_information_;
  bool request_problem_information_;
  uint8_t negotiated_protocol_version_;
  bool version_negotiated_;
  bool allow_mqtt3x_;

  MQTTBuffer* serialize_buffer_;  // 复用的序列化缓冲区
  MQTTBuffer* qos0_header_;       // 同线程 QoS0 直发复用的报文头

  // 写入锁状态和条件变量，支持超时等待
  mutable std::atomic<bool> write_lock_acquired_;
  mutable CoroCondition write_lock_condition_;

  // Session manager
  GlobalSessionManager* session_manager_;
  std::shared_ptr<SessionQueueBudget> queue_budget_;
  static void note_queue_stall(void* budget);
  void finish_queue_send(int result, bool blocked);

  // Authentication manager
  auth::AuthManager* auth_manager_;

  // Current authenticated user info
  auth::UserInfo* current_user_info_;
  auth::ClientAuthContext* current_auth_context_;

  // Helper method to unregister from session manager
  void cleanup_session_registration(const char* context = nullptr);

  // Helper method to register with session manager
  int register_session_with_manager();

  // Helper methods for CONNECT auth/reject flow
  int ensure_auth_state();
  int reject_connect_request(uint8_t protocol_version, ReasonCode reason_code, int err_code);

  const ProtocolLimits* protocol_limits_;
  uint16_t client_keep_alive_;
  bool client_requested_session_expiry_;

  ConnectionWatch watch_;
  std::chrono::steady_clock::time_point established_{};
  bool established_set_ = false;
  std::shared_ptr<SessionTakeoverGate> takeover_gate_;
  std::atomic<bool> takeover_pending_{false};
  bool cleanup_finished_ = false;
  bool protocol_fault_noted_ = false;

  void arm_connection_watch();
  int fail_protocol(ReasonCode reason, int err);
  int close_for_flow(ReasonCode reason, int err);
  template <typename Serialize>
  int send_within_client_limit(Packet* packet, Serialize serialize);
  void signal_takeover_done();
  void sync_server_flow_limits();
  int remember_will(const ConnectPacket* packet);
  void release_will_properties();
  WillBody snapshot_will() const;
  void dispose_will();
  uint32_t inbound_packet_limit() const;
  static int claim_outbound_packet_id(uint16_t id, void* arg);
  ConnectionFlow::Allocation allocate_outbound_packet_id(uint8_t qos = 0);

 protected:
  virtual int transmit_serialized(const uint8_t* data, size_t size);
  virtual int transmit_parts(const uint8_t* head, size_t head_size, const uint8_t* body,
                             size_t body_size);
};

}  // namespace mqtt
