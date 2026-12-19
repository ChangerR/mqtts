#pragma once
#include <netinet/in.h>
#include <sys/socket.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include "logger.h"
#include "mqtt_buffer.h"
#include "mqtt_define.h"

class MQTTSocket
{
 public:
  MQTTSocket(int fd = -1)
      : fd_(fd),
        connected_(fd >= 0),
        graceful_close_pending_(false),
        send_blocked_(false),
        send_block_hook_(NULL),
        send_block_arg_(NULL),
        buffered_unread_(0),
        peer_port_(0),
        sndbuf_(0),
        estimated_outq_(-1)
  {
  }
  // 析构必须释放 fd。优雅关闭若还没排空，这里清掉标志后按普通关闭处理，避免泄漏。
  virtual ~MQTTSocket()
  {
    graceful_close_pending_ = false;
    close();
  }

  // Socket operations
  int listen(const char* ip, int port, bool reuse = true, int backlog = 128);
  int accept(MQTTSocket*& client);  // 返回具体错误码
  // 只做 accept，不分配对象。EAGAIN 返回 MQ_ERR_SOCKET_ACCEPT_WOULDBLOCK。
  int accept_raw(int& fd, struct sockaddr_in& addr, socklen_t& len);
  // 在调用线程用 root 分配器构造客户端 socket，失败时关闭 fd。
  // root 分配器是线程局部的，必须在最终处理该连接的线程上调用。
  static int adopt_accepted(int fd, const struct sockaddr_in& addr, socklen_t len,
                            MQTTSocket*& client);
  int connect(const char* ip, int port);
  // Fill peer_addr_/peer_port_ from an address already returned by accept().
  // getpeername() can fail after a RST even when accept() supplied the endpoint.
  bool set_peer_endpoint(const struct sockaddr* addr, socklen_t len);
  int send(const uint8_t* buf, int len, int timeout_ms = 5000);
  int send(const mqtt::MQTTBuffer& buffer);
  // 一次系统调用提交头部和载荷。拆成两次 send 时，TCP_NODELAY 会把头部单独推出去，
  // 对端一次 recv 就只看到没有载荷的 PUBLISH。
  int send_parts(const uint8_t* head, int head_len, const uint8_t* body, int body_len,
                 int timeout_ms = 5000);
  // 发送队列已过半，或一个字节都还没写出就遇到 EAGAIN 时返回 MQ_ERR_SOCKET_TIMEOUT，
  // 不关连接，并记下写阻塞。已经写出一部分则必须写完，否则对端会看到半截报文。
  int try_send_parts(const uint8_t* head, int head_len, const uint8_t* body, int body_len);
  // 仅属主线程。send/send_parts 遇到 EAGAIN 时置位，读取后清除。
  bool take_send_blocked()
  {
    const bool blocked = send_blocked_;
    send_blocked_ = false;
    return blocked;
  }
  // 每次准备为 EAGAIN 让出前调用。用来在写还没返回时就通知会话配额。
  void set_send_block_hook(void (*hook)(void*), void* arg)
  {
    send_block_hook_ = hook;
    send_block_arg_ = arg;
  }
  int recv(char* buf, int& len);
  // deadline_ms 是 steady_clock 的绝对毫秒。小于 0 表示一直等到有数据或对端关闭。
  // 截止时间到了仍没有字节时返回 MQ_ERR_SOCKET_TIMEOUT，不把套接字标成断开。
  int recv(char* buf, int& len, int64_t deadline_ms);
  int recv(mqtt::MQTTBuffer& buffer, int& len);
  bool is_websocket_upgrade_request(int timeout_ms = 1000);
  int close();
  // 只关写方向并留下未读数据。立刻 close() 时，接收队列非空会让内核发 RST，
  // 对端因此读不到刚写出的 DISCONNECT。connected_ 置 false，发送路径不再写。
  int shutdown_write();
  bool graceful_close_pending() const { return graceful_close_pending_; }
  // 协议读缓冲里已经离开套接字、尚未解析的字节。排空时和之后才 recv 到的字节加在一起。
  void account_buffered_unread(size_t bytes) { buffered_unread_ += bytes; }
  int drain_and_close(int max_wait_ms, size_t max_bytes);

  static const int kGracefulDrainMs;
  static const size_t kGracefulDrainBytes;

  // Socket configuration
  int set_nonblocking(bool nonblocking = true);
  int set_keepalive(bool keepalive = true, int idle = 60, int interval = 10, int count = 3);
  int set_buffer_size(int rcvbuf = 64 * 1024, int sndbuf = 64 * 1024);
  int set_reuse_addr(bool reuse = true);
  int set_tcp_nodelay(bool nodelay = true);

  // Status check
  bool is_connected() const { return connected_; }
  int get_fd() const { return fd_; }
  std::string get_peer_addr() const;
  int get_peer_port() const;

  // Static methods
  static int create_tcp_socket(MQTTSocket*& out_socket);
  static void set_addr(const char* ip, const unsigned short port, struct sockaddr_in& addr);

 private:
  int fd_;
  bool connected_;
  // 仅属主线程访问。
  bool graceful_close_pending_;
  bool send_blocked_;
  void (*send_block_hook_)(void*);
  void* send_block_arg_;
  size_t buffered_unread_;
  std::string peer_addr_;
  int peer_port_;
  // 仅属主线程。getsockopt(SO_SNDBUF) 的缓存，改缓冲后清零。
  int sndbuf_;
  // 仅属主线程。按上次 TIOCOUTQ 加上随后写出的字节估计发送队列；-1 表示还没测过。
  int estimated_outq_;

  int check_socket_error();
  bool update_peer_info();
  void mark_send_blocked();
};
