#ifndef MQTT_CONFIG_H
#define MQTT_CONFIG_H

#include <cstdint>
#include <string>
#include <map>
#include <vector>

// 前向声明
namespace YAML {
class Node;
}

namespace mqtt {

/**
 * @brief 服务器配置
 */
struct PersistenceConfig {
  bool enabled = false;
  // Preserve the legacy basename so upgrades refuse an old SQLite file instead
  // of silently starting an empty store at a different default location.
  std::string path = "mqtts-sessions.db";
  size_t partitions = 4;
  size_t segment_bytes = 16 * 1024 * 1024;
  uint64_t max_disk_bytes = 4ULL * 1024 * 1024 * 1024;
  uint32_t checkpoint_interval_ms = 30000;
  uint32_t max_session_expiry_seconds = 86400;
  size_t max_sessions = 10000;
  size_t max_subscriptions_per_session = 128;
  size_t max_messages = 100000;
  size_t max_messages_per_session = 10000;
  size_t max_bytes_per_session = 32 * 1024 * 1024;
  // Isolation permits a reported gap while keeping previously accepted records.
  std::string overflow_policy = "reject";
  size_t max_bytes = 256 * 1024 * 1024;
  size_t max_requests = 1024;
  size_t max_request_bytes = 16 * 1024 * 1024;
  size_t max_inflight = 32;
};

struct ServerConfig
{
  std::string bind_address = "0.0.0.0";  // 绑定地址
  uint16_t port = 1883;                  // 监听端口
  int max_connections = 1000;            // 最大连接数
  int backlog = 128;                     // socket backlog
  int thread_count = 1;                  // 线程数
};

/**
 * @brief MQTT协议配置
 */
struct MQTTProtocolConfig
{
  uint32_t max_packet_size = 1024 * 1024;         // 最大包大小 (1MB)
  uint16_t keep_alive_default = 60;               // 已废弃，配置里出现时忽略并 WARN
  uint16_t keep_alive_max = 3600;                 // 最大保活时间(秒)
  uint32_t connect_timeout_seconds = 10;          // 连接建立后等待完整 CONNECT 的秒数，超时直接关闭
  bool implicit_no_local = false;                 // 兼容开关。默认 false，发布者会收到自己的消息
  uint8_t max_qos = 2;                            // 最大QoS级别
  bool retain_available = true;                   // 是否支持retain消息
  bool wildcard_subscription_available = true;    // 是否支持通配符订阅
  bool subscription_identifier_available = false; // 本版本不实现，配成 true 时启动失败
  bool shared_subscription_available = false;     // 本版本不实现，配成 true 时启动失败
  uint16_t topic_alias_maximum = 16;              // 主题别名最大值
  uint16_t receive_maximum = 65535;               // 接收最大值
  bool allow_mqtt3x = true;                       // 是否允许 MQTT 3.1 / 3.1.1
  std::string v3_quota_exceeded_action = "ack";  // 3.1/3.1.1 全部在线目标被拒：ack 或 disconnect
  uint32_t max_queued_messages_per_session = 2000;
  uint32_t max_queued_messages_per_thread = 100000;
  int publish_backpressure_max_wait_ms = 100;
};

// 保留消息限额。内存库按这些值截断；落盘格式不在这份改动里。
struct RetainConfig
{
  size_t max_messages = 100000;
  size_t max_payload_bytes = 0;  // 0 表示采用 mqtt.max_packet_size
  size_t max_total_bytes = 256 * 1024 * 1024;
  size_t max_deliver_per_subscribe = 1000;
};

/**
 * @brief 内存配置
 */
struct MemoryConfig
{
  // 读缓冲和解析出的报文各占一份 1MiB 报文，再加 128KiB 每连接状态空间：
  // client_max_size 至少为 2 × max_packet_size + 128KiB。
  size_t client_max_size = 2 * 1048576 + 128 * 1024;
};

/**
 * @brief WebSocket配置
 */
struct WebSocketConfig
{
  bool enabled = false;                         // 是否启用WebSocket服务器
  std::string bind_address = "0.0.0.0";        // 绑定地址
  uint16_t port = 8080;                         // 监听端口
  int max_connections = 10000;                  // 最大连接数
  int thread_count = 2;                         // 线程数
  int backlog = 128;                            // socket backlog
  size_t max_frame_size = 1048576;             // 最大帧大小(字节)
  size_t max_message_size = 10485760;          // 最大消息大小(字节)
  int handshake_timeout = 10;                   // 握手超时时间(秒)
  int ping_interval = 30;                       // Ping间隔(秒)
  int pong_timeout = 10;                        // Pong超时时间(秒)
  std::string message_format = "json";          // 消息格式: json, mqtt_packet, text_protocol
};

/**
 * @brief 日志配置
 */
struct LogConfig
{
  std::string level = "info";  // 日志级别: trace, debug, info, warn, error, critical
  std::string file_path = "";  // 日志文件路径，空字符串表示输出到控制台
  size_t max_file_size = 100 * 1024 * 1024;  // 日志文件最大大小 (100MB)
  int max_files = 10;                        // 最大日志文件数量
  bool flush_immediately = false;            // 是否立即刷新
};

/**
 * @brief 事件转发配置
 */
struct EventForwardingConfig
{
  bool enabled = false;                    // 是否启用事件转发
  std::string server_host = "";            // 目标服务器地址
  int server_port = 0;                     // 目标服务器端口
  int worker_thread_count = 2;             // 工作线程数量
  int coroutines_per_thread = 4;           // 每个线程的协程数量
  int connection_timeout_ms = 5000;        // 连接超时时间（毫秒）
  int request_timeout_ms = 10000;          // 请求超时时间（毫秒）
  int max_batch_size = 100;                // 最大批次大小
  int batch_timeout_ms = 1000;             // 批次超时时间（毫秒）
  size_t max_queue_size = 10000;           // 最大队列大小
  int queue_drop_policy = 0;               // 队列丢弃策略：0=丢弃最旧，1=丢弃最新
  bool forward_login_events = true;        // 是否转发登录事件
  bool forward_logout_events = true;       // 是否转发登出事件
  bool forward_publish_events = true;      // 是否转发发布事件
  bool include_payload = false;            // 是否包含载荷数据
  size_t max_payload_size = 1024;          // 最大载荷大小（超过则不包含）
};

/**
 * @brief 监控配置
 */
struct MonitoringConfig
{
  bool enabled = true;                     // 是否启用进程监控
  int interval_seconds = 5;                // 监控间隔（秒）
  bool verbose_output = true;              // 是否启用详细输出
  std::string json_output_file = "";       // JSON状态输出文件路径，空字符串表示不输出
};

/**
 * @brief 认证提供者配置
 */
struct AuthProviderConfig
{
  std::string type = "";                   // 提供者类型：sqlite, redis, ldap等
  int priority = 100;                      // 优先级（数字越小优先级越高）
  bool enabled = true;                     // 是否启用
  std::map<std::string, std::string> settings;  // 提供者特定设置
};

/**
 * @brief SQLite认证配置
 */
struct SQLiteAuthConfig
{
  std::string db_path = "auth.db";         // 数据库文件路径
  int connection_pool_size = 10;           // 连接池大小
  int max_retry_count = 3;                 // 最大重试次数
  int retry_delay_ms = 100;                // 重试延迟（毫秒）
  int query_timeout_ms = 5000;             // 查询超时（毫秒）
  bool enable_wal_mode = true;             // 是否启用WAL模式
  bool enable_foreign_keys = true;         // 是否启用外键约束
  int cache_size_kb = 2048;                // SQLite缓存大小（KB）
};

/**
 * @brief Redis认证配置
 */
struct RedisAuthConfig
{
  std::string host = "127.0.0.1";          // Redis服务器地址
  int port = 6379;                         // Redis服务器端口
  std::string password = "";               // Redis密码
  int database = 0;                        // Redis数据库索引
  int connection_pool_size = 10;           // 连接池大小
  int max_retry_count = 3;                 // 最大重试次数
  int retry_delay_ms = 100;                // 重试延迟（毫秒）
  int connect_timeout_ms = 5000;           // 连接超时（毫秒）
  int command_timeout_ms = 5000;           // 命令超时（毫秒）
  int keepalive_interval_s = 30;           // 保活间隔（秒）
  std::string key_prefix = "mqtt:auth:";   // Redis键前缀
  int cache_ttl_seconds = 300;             // 缓存TTL（秒）
};

/**
 * @brief 认证配置
 */
struct AuthConfig
{
  bool enabled = false;                    // 是否启用认证
  bool allow_anonymous = false;            // 是否允许匿名连接
  bool cache_enabled = true;               // 是否启用认证缓存
  int cache_ttl_seconds = 300;             // 缓存TTL（秒）
  
  std::vector<AuthProviderConfig> providers;  // 认证提供者列表
  SQLiteAuthConfig sqlite;                 // SQLite认证配置
  RedisAuthConfig redis;                   // Redis认证配置
};

/**
 * @brief 主配置结构
 */
struct Config
{
  PersistenceConfig persistence;
  ServerConfig server;
  MQTTProtocolConfig mqtt;
  MemoryConfig memory;
  RetainConfig retain;
  LogConfig log;
  EventForwardingConfig event_forwarding;
  MonitoringConfig monitoring;
  AuthConfig auth;

  int effective_thread_count() const;
};

// 启动时从 Config 冻结，各线程只读共享。不要在连接路径上修改。
struct ProtocolLimits
{
  uint32_t max_packet_size = 1024 * 1024;
  uint16_t keep_alive_max = 3600;
  uint32_t connect_timeout_seconds = 10;
  bool implicit_no_local = false;
  uint8_t max_qos = 2;
  bool retain_available = true;
  bool wildcard_subscription_available = true;
  bool subscription_identifier_available = false;
  bool shared_subscription_available = false;
  uint16_t topic_alias_maximum = 16;
  uint16_t receive_maximum = 65535;
  bool allow_mqtt3x = true;
  std::string v3_quota_exceeded_action = "ack";
  uint32_t max_queued_messages_per_session = 2000;
  uint32_t max_queued_messages_per_thread = 100000;
  int publish_backpressure_max_wait_ms = 100;
  bool persistence_enabled = false;
  RetainConfig retain;

  static ProtocolLimits defaults() { return ProtocolLimits(); }

  static ProtocolLimits from_config(const Config& config)
  {
    ProtocolLimits limits;
    limits.max_packet_size = config.mqtt.max_packet_size;
    limits.keep_alive_max = config.mqtt.keep_alive_max;
    limits.connect_timeout_seconds = config.mqtt.connect_timeout_seconds;
    limits.implicit_no_local = config.mqtt.implicit_no_local;
    limits.max_qos = config.mqtt.max_qos;
    limits.retain_available = config.mqtt.retain_available;
    limits.wildcard_subscription_available = config.mqtt.wildcard_subscription_available;
    limits.subscription_identifier_available = config.mqtt.subscription_identifier_available;
    limits.shared_subscription_available = config.mqtt.shared_subscription_available;
    limits.topic_alias_maximum = config.mqtt.topic_alias_maximum;
    limits.receive_maximum = config.mqtt.receive_maximum;
    limits.allow_mqtt3x = config.mqtt.allow_mqtt3x;
    limits.v3_quota_exceeded_action = config.mqtt.v3_quota_exceeded_action;
    limits.max_queued_messages_per_session = config.mqtt.max_queued_messages_per_session;
    limits.max_queued_messages_per_thread = config.mqtt.max_queued_messages_per_thread;
    limits.publish_backpressure_max_wait_ms = config.mqtt.publish_backpressure_max_wait_ms;
    limits.persistence_enabled = config.persistence.enabled;
    limits.retain = config.retain;
    return limits;
  }
};

/**
 * @brief 配置管理器
 */
class ConfigManager
{
 public:
  ConfigManager();
  ~ConfigManager();

  // 禁止拷贝构造和赋值
  ConfigManager(const ConfigManager&) = delete;
  ConfigManager& operator=(const ConfigManager&) = delete;

  /**
   * @brief 从YAML文件加载配置
   * @param config_file 配置文件路径
   * @return 0成功，非0失败
   */
  int load_from_file(const std::string& config_file);

  /**
   * @brief 验证配置有效性
   * @return 0有效，非0无效
   */
  int validate();

  /**
   * @brief 获取配置
   * @return 配置引用
   */
  const Config& get_config() const { return config_; }

  // 未知键、废弃键、本版本不生效的键。加载失败时也会保留已发现的警告。
  const std::vector<std::string>& warnings() const { return warnings_; }
  const std::string& last_error() const { return last_error_; }

  /**
   * @brief 获取可修改的配置
   * @return 配置引用
   */
  Config& get_mutable_config() { return config_; }

 private:
  Config config_;
  std::vector<std::string> warnings_;
  std::string last_error_;

  void note_warning(const std::string& message);
  void note_error(const std::string& message);
  void audit_config(const YAML::Node& root);
  void audit_map(const YAML::Node& node, const std::string& path,
                 const std::vector<const char*>& effective,
                 const std::vector<const char*>& deprecated);
  void audit_auth(const YAML::Node& node);
  void warn_leaves(const YAML::Node& node, const std::string& path, const char* reason);

  // 解析辅助方法
  void parse_server_config(const YAML::Node& node);
  void parse_mqtt_config(const YAML::Node& node);
  void parse_memory_config(const YAML::Node& node);
  void parse_retain_config(const YAML::Node& node);
  void parse_log_config(const YAML::Node& node);
  void parse_event_forwarding_config(const YAML::Node& node);
  void parse_monitoring_config(const YAML::Node& node);
  void parse_auth_config(const YAML::Node& node);
  void parse_sqlite_auth_config(const YAML::Node& node);
  void parse_redis_auth_config(const YAML::Node& node);
};

}  // namespace mqtt

#endif  // MQTT_CONFIG_H
