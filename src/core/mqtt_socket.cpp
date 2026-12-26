#include "mqtt_socket.h"
#include "logger.h"
#include "mqtt_allocator.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <chrono>
#include <limits>

#include "mqtt_runtime.h"

const int MQTTSocket::kGracefulDrainMs = 500;
const size_t MQTTSocket::kGracefulDrainBytes = 1024 * 1024;

void MQTTSocket::mark_send_blocked()
{
  send_blocked_ = true;
  if (send_block_hook_ != NULL) {
    send_block_hook_(send_block_arg_);
  }
}

int MQTTSocket::listen(const char* ip, int port, bool reuse, int backlog)
{
  int ret = MQ_SUCCESS;
  struct sockaddr_in addr;
  int sock_ret = -1;

  // Set socket options
  if (MQ_FAIL(set_reuse_addr(reuse))) {
    LOG_ERROR("Failed to set SO_REUSEADDR option");
    return MQ_ERR_SOCKET;
  }

  if (MQ_FAIL(set_tcp_nodelay(true))) {
    LOG_WARN("Failed to set TCP_NODELAY option");
  }

  if (MQ_FAIL(set_buffer_size())) {
    LOG_WARN("Failed to set socket buffer size");
  }

  // Set socket to non-blocking mode
  if (MQ_FAIL(set_nonblocking(true))) {
    LOG_ERROR("Failed to set socket to non-blocking mode");
    return MQ_ERR_SOCKET;
  }

  set_addr(ip, port, addr);
  sock_ret = bind(fd_, (struct sockaddr*)&addr, sizeof(addr));
  if (sock_ret != 0) {
    LOG_ERROR("Failed to bind socket to {}:{} - {}", ip, port, strerror(errno));
    ret = MQ_ERR_SOCKET_BIND;
    close();
  }

  if (MQ_SUCC(ret)) {
    sock_ret = ::listen(fd_, backlog);
    if (sock_ret != 0) {
      LOG_ERROR("Failed to listen on socket - {}", strerror(errno));
      ret = MQ_ERR_SOCKET_LISTEN;
      close();
    }
  }

  if (MQ_SUCC(ret)) {
    mqtt::runtime::current_runtime().enable_async_syscalls();
    LOG_INFO("Socket listening on {}:{} (backlog: {})", ip, port, backlog);
  }

  return ret;
}

int MQTTSocket::accept_raw(int& fd, struct sockaddr_in& addr, socklen_t& len)
{
  int ret = MQ_SUCCESS;
  bool accepted = false;
  fd = -1;
  while (!accepted && MQ_SUCC(ret)) {
    // accept() writes the actual address length back into len. Reset it every
    // iteration, including after EINTR, or a later accept can see a truncated endpoint.
    len = sizeof(addr);
    const int new_fd = mqtt::runtime::current_runtime().accept(fd_, (struct sockaddr*)&addr, &len);
    if (new_fd < 0) {
      if (errno == EINTR) {
        continue;
      } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
        ret = MQ_ERR_SOCKET_ACCEPT_WOULDBLOCK;
      } else {
        LOG_ERROR("Failed to accept connection - {}", strerror(errno));
        ret = MQ_ERR_SOCKET_ACCEPT;
      }
    } else {
      fd = new_fd;
      accepted = true;
    }
  }
  return ret;
}

int MQTTSocket::adopt_accepted(int fd, const struct sockaddr_in& addr, socklen_t len,
                               MQTTSocket*& client)
{
  int ret = MQ_SUCCESS;
  MQTTAllocator* root = NULL;
  client = NULL;
  if (fd < 0) {
    ret = MQ_ERR_INVALID_ARGS;
  } else {
    root = MQ_MEM_MANAGER.get_root_allocator();
    if (MQ_ISNULL(root)) {
      LOG_ERROR("Failed to get root allocator");
      ::close(fd);
      ret = MQ_ERR_SOCKET_ALLOC;
    } else {
      client = (MQTTSocket*)root->allocate(sizeof(MQTTSocket));
      if (MQ_ISNULL(client)) {
        LOG_ERROR("Failed to allocate socket client");
        ::close(fd);
        ret = MQ_ERR_SOCKET_ALLOC;
      } else {
        new (client) MQTTSocket(fd);
        client->connected_ = true;
        if (!client->set_peer_endpoint(reinterpret_cast<const struct sockaddr*>(&addr), len)) {
          client->~MQTTSocket();
          root->deallocate(client, sizeof(MQTTSocket));
          client = NULL;
          ret = MQ_ERR_SOCKET;
        } else {
          client->set_nonblocking(true);
          // 监听套接字上的 TCP_NODELAY 不会带到 accept 出来的连接。小 PUBLISH 若被
          // Nagle 扣住，对端延迟确认时尾延迟会到二十毫秒附近。
          if (MQ_FAIL(client->set_tcp_nodelay(true))) {
            LOG_WARN("Failed to set TCP_NODELAY option");
          }
        }
      }
    }
  }
  return ret;
}

int MQTTSocket::accept(MQTTSocket*& client)
{
  int ret = MQ_SUCCESS;
  bool done = false;
  client = NULL;
  while (!done && MQ_SUCC(ret)) {
    int fd = -1;
    struct sockaddr_in addr;
    socklen_t len = 0;
    if (MQ_FAIL(accept_raw(fd, addr, len))) {
      done = true;
    } else if (MQ_FAIL(adopt_accepted(fd, addr, len, client))) {
      if (ret == MQ_ERR_SOCKET_ALLOC || ret == MQ_ERR_INVALID_ARGS) {
        done = true;
      } else {
        // Unknown endpoint: the fd is already closed. Take the next connection.
        ret = MQ_SUCCESS;
        client = NULL;
      }
    } else {
      done = true;
      LOG_DEBUG("Accepted new connection from {}:{}", client->get_peer_addr(),
                client->get_peer_port());
    }
  }
  return ret;
}

int MQTTSocket::connect(const char* ip, int port)
{
  int ret = MQ_SUCCESS;
  struct sockaddr_in addr;

  set_addr(ip, port, addr);

  if (::connect(fd_, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
    LOG_ERROR("Failed to connect to {}:{} - {}", ip, port, strerror(errno));
    ret = MQ_ERR_SOCKET_CONNECT;
    close();
  } else {
    connected_ = true;
    if (!update_peer_info()) {
      close();
      return MQ_ERR_SOCKET_CONNECT;
    }
    LOG_INFO("Connected to {}:{}", ip, port);
  }

  return ret;
}

int MQTTSocket::send(const uint8_t* buf, int len, int timeout_ms)
{
  int ret = MQ_SUCCESS;
  estimated_outq_ = -1;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));

  if (!connected_) {
    // MQ_ERR_SOCKET is not logged here. send_parts_with_lock and
    // deliver_publish also skip this code. PUBACK, retain replay, and will
    // delivery do not go through process_send_task; a peer disconnect is
    // recorded on the connection/teardown path.
    ret = MQ_ERR_SOCKET;
  } else {
    int total_sent = 0;
    while (total_sent < len && MQ_SUCC(ret)) {
      if (!connected_ || fd_ < 0 || std::chrono::steady_clock::now() >= deadline) {
        ret = MQ_ERR_SOCKET_SEND;
        break;
      }
      int sent = ::send(fd_, buf + total_sent, len - total_sent, MSG_NOSIGNAL | MSG_DONTWAIT);
      if (sent < 0) {
        if (errno == EINTR)
          continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          mark_send_blocked();
          // libco permits one epoll waiter per descriptor. The receive
          // coroutine may already be waiting on fd_; a second registration
          // can lose the write wakeup and stall until its timeout. A duplicate
          // descriptor gives the send coroutine an independent poll entry.
          // libco does not forward F_DUPFD_CLOEXEC in its fcntl hook.
          int write_poll = static_cast<int>(::syscall(SYS_fcntl, fd_, F_DUPFD_CLOEXEC, 0));
          auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                               deadline - std::chrono::steady_clock::now())
                               .count();
          // 50ms 一片。等待期间 send_blocked 一直为 1，超过 20ms 宽限期后按慢消费者处理。
          int ready =
              write_poll < 0
                  ? -1
                  : mqtt::runtime::current_runtime().wait_writable(
                        write_poll, int(std::max<int64_t>(1, std::min<int64_t>(50, remaining))));
          if (write_poll >= 0)
            ::close(write_poll);
          if (ready < 0) {
            LOG_ERROR("Failed to wait for socket to become writable - {}", strerror(errno));
            connected_ = false;
            ret = MQ_ERR_SOCKET_SEND;
          }
          continue;
        } else {
          LOG_ERROR("Failed to send data - {}", strerror(errno));
          connected_ = false;  // Mark socket as disconnected
          ret = MQ_ERR_SOCKET_SEND;
        }
      } else if (sent == 0) {
        ret = MQ_ERR_SOCKET_SEND;
      } else {
        total_sent += sent;
      }
    }
    // A partial MQTT frame cannot be resumed as a new packet on this socket.
    if (MQ_FAIL(ret))
      close();
  }

  return ret;
}

int MQTTSocket::send_parts(const uint8_t* head, int head_len, const uint8_t* body, int body_len,
                           int timeout_ms)
{
  int ret = MQ_SUCCESS;
  estimated_outq_ = -1;
  if (head_len < 0 || body_len < 0 || (head_len == 0 && body_len == 0) || (head_len > 0 && !head) ||
      (body_len > 0 && !body)) {
    ret = MQ_ERR_INVALID_ARGS;
  } else if (body_len == 0) {
    ret = send(head, head_len, timeout_ms);
  } else if (head_len == 0) {
    ret = send(body, body_len, timeout_ms);
  } else if (!connected_) {
    // MQ_ERR_SOCKET is not logged here. send_parts_with_lock and
    // deliver_publish also skip this code. PUBACK, retain replay, and will
    // delivery do not go through process_send_task; a peer disconnect is
    // recorded on the connection/teardown path.
    ret = MQ_ERR_SOCKET;
  } else {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));
    const int total = head_len + body_len;
    int sent_total = 0;
    while (sent_total < total && MQ_SUCC(ret)) {
      if (!connected_ || fd_ < 0 || std::chrono::steady_clock::now() >= deadline) {
        ret = MQ_ERR_SOCKET_SEND;
      } else {
        struct iovec iov[2];
        int iovcnt = 0;
        if (sent_total < head_len) {
          iov[iovcnt].iov_base = const_cast<uint8_t*>(head) + sent_total;
          iov[iovcnt].iov_len = static_cast<size_t>(head_len - sent_total);
          ++iovcnt;
          iov[iovcnt].iov_base = const_cast<uint8_t*>(body);
          iov[iovcnt].iov_len = static_cast<size_t>(body_len);
          ++iovcnt;
        } else {
          const int body_off = sent_total - head_len;
          iov[iovcnt].iov_base = const_cast<uint8_t*>(body) + body_off;
          iov[iovcnt].iov_len = static_cast<size_t>(body_len - body_off);
          ++iovcnt;
        }
        struct msghdr message = {};
        message.msg_iov = iov;
        message.msg_iovlen = static_cast<size_t>(iovcnt);
        const int sent = ::sendmsg(fd_, &message, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent < 0) {
          if (errno == EINTR) {
            continue;
          } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            mark_send_blocked();
            int write_poll = static_cast<int>(::syscall(SYS_fcntl, fd_, F_DUPFD_CLOEXEC, 0));
            auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 deadline - std::chrono::steady_clock::now())
                                 .count();
            int ready =
                write_poll < 0
                    ? -1
                    : mqtt::runtime::current_runtime().wait_writable(
                          write_poll, int(std::max<int64_t>(1, std::min<int64_t>(50, remaining))));
            if (write_poll >= 0) {
              ::close(write_poll);
            }
            if (ready < 0) {
              LOG_ERROR("Failed to wait for socket to become writable - {}", strerror(errno));
              connected_ = false;
              ret = MQ_ERR_SOCKET_SEND;
            }
          } else {
            LOG_ERROR("Failed to send data - {}", strerror(errno));
            connected_ = false;
            ret = MQ_ERR_SOCKET_SEND;
          }
        } else if (sent == 0) {
          ret = MQ_ERR_SOCKET_SEND;
        } else {
          sent_total += sent;
        }
      }
    }
    if (MQ_FAIL(ret)) {
      close();
    }
  }
  return ret;
}

int MQTTSocket::try_send_parts(const uint8_t* head, int head_len, const uint8_t* body, int body_len)
{
  int ret = MQ_SUCCESS;
  if (head_len < 0 || body_len < 0 || (head_len == 0 && body_len == 0) || (head_len > 0 && !head) ||
      (body_len > 0 && !body)) {
    ret = MQ_ERR_INVALID_ARGS;
  } else if (!connected_ || fd_ < 0) {
    ret = MQ_ERR_SOCKET;
  } else {
    const int total = head_len + body_len;
    // TIOCOUTQ 只计载荷字节，skb 开销会让实际可写小于 SO_SNDBUF。留一半余量，
    // 放不下整包就不要写。半截报文只能等对端腾出缓冲，发布协程会被堵住。
    // 对端读走只会让队列变短，所以两次 ioctl 之间按已写出字节累加是上限估计。
    if (sndbuf_ <= 0) {
      int sndbuf = 0;
      socklen_t sndbuf_len = sizeof(sndbuf);
      if (::getsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &sndbuf, &sndbuf_len) == 0 && sndbuf > 0) {
        sndbuf_ = sndbuf;
      }
    }
    if (sndbuf_ > 0) {
      const int limit = sndbuf_ / 2;
      if (estimated_outq_ < 0 || estimated_outq_ + total > limit) {
        int queued = 0;
        if (::ioctl(fd_, TIOCOUTQ, &queued) == 0) {
          estimated_outq_ = queued;
        }
      }
      if (estimated_outq_ >= 0 && estimated_outq_ + total > limit) {
        mark_send_blocked();
        ret = MQ_ERR_SOCKET_TIMEOUT;
      }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
    int sent_total = 0;
    while (MQ_SUCC(ret) && sent_total < total) {
      if (!connected_ || fd_ < 0 || std::chrono::steady_clock::now() >= deadline) {
        ret = MQ_ERR_SOCKET_SEND;
      } else {
        struct iovec iov[2];
        int iovcnt = 0;
        if (sent_total < head_len) {
          iov[iovcnt].iov_base = const_cast<uint8_t*>(head) + sent_total;
          iov[iovcnt].iov_len = static_cast<size_t>(head_len - sent_total);
          ++iovcnt;
          if (body_len > 0) {
            iov[iovcnt].iov_base = const_cast<uint8_t*>(body);
            iov[iovcnt].iov_len = static_cast<size_t>(body_len);
            ++iovcnt;
          }
        } else {
          const int body_off = sent_total - head_len;
          iov[iovcnt].iov_base = const_cast<uint8_t*>(body) + body_off;
          iov[iovcnt].iov_len = static_cast<size_t>(body_len - body_off);
          ++iovcnt;
        }
        struct msghdr message = {};
        message.msg_iov = iov;
        message.msg_iovlen = static_cast<size_t>(iovcnt);
        const int sent = ::sendmsg(fd_, &message, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent < 0) {
          if (errno == EINTR) {
            continue;
          } else if ((errno == EAGAIN || errno == EWOULDBLOCK) && sent_total == 0) {
            mark_send_blocked();
            ret = MQ_ERR_SOCKET_TIMEOUT;
          } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            mark_send_blocked();
            int write_poll = static_cast<int>(::syscall(SYS_fcntl, fd_, F_DUPFD_CLOEXEC, 0));
            auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 deadline - std::chrono::steady_clock::now())
                                 .count();
            int ready =
                write_poll < 0
                    ? -1
                    : mqtt::runtime::current_runtime().wait_writable(
                          write_poll, int(std::max<int64_t>(1, std::min<int64_t>(50, remaining))));
            if (write_poll >= 0) {
              ::close(write_poll);
            }
            if (ready < 0) {
              LOG_ERROR("Failed to wait for socket to become writable - {}", strerror(errno));
              connected_ = false;
              ret = MQ_ERR_SOCKET_SEND;
            }
          } else {
            LOG_ERROR("Failed to send data - {}", strerror(errno));
            connected_ = false;
            ret = MQ_ERR_SOCKET_SEND;
          }
        } else if (sent == 0) {
          ret = MQ_ERR_SOCKET_SEND;
        } else {
          sent_total += sent;
        }
      }
    }
    if (MQ_SUCC(ret) && estimated_outq_ >= 0) {
      estimated_outq_ += sent_total;
    } else if (ret == MQ_ERR_SOCKET_TIMEOUT) {
      estimated_outq_ = -1;
    }
    if (MQ_FAIL(ret) && ret != MQ_ERR_SOCKET_TIMEOUT) {
      close();
    }
  }
  return ret;
}

int MQTTSocket::send(const mqtt::MQTTBuffer& buffer)
{
  int ret = 0;
  if (buffer.empty()) {
    ret = MQ_SUCCESS;
  } else if (buffer.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    LOG_ERROR("Buffer too large to send: {} bytes", buffer.size());
    ret = MQ_ERR_INVALID_ARGS;
  } else {
    ret = send(buffer.data(), static_cast<int>(buffer.size()));
  }
  return ret;
}

int MQTTSocket::recv(char* buf, int& len)
{
  return recv(buf, len, -1);
}

int MQTTSocket::recv(char* buf, int& len, int64_t deadline_ms)
{
  int ret = MQ_SUCCESS;

  if (!connected_) {
    LOG_ERROR("Socket not connected");
    ret = MQ_ERR_SOCKET;
  } else {
    while (MQ_SUCC(ret) && connected_) {
      int received = ::recv(fd_, buf, len, MSG_NOSIGNAL);
      if (received < 0) {
        if (errno == EINTR) {
          continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
          const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count();
          if (deadline_ms >= 0 && now_ms >= deadline_ms) {
            ret = MQ_ERR_SOCKET_TIMEOUT;
            break;
          }
          int wait_ms = 1000;
          if (deadline_ms >= 0) {
            const int64_t remaining = deadline_ms - now_ms;
            if (remaining < wait_ms) {
              wait_ms = remaining > 0 ? static_cast<int>(remaining) : 0;
            }
          }
          const int waited = mqtt::runtime::current_runtime().wait_readable(fd_, wait_ms);
          if (waited < 0) {
            LOG_ERROR("Failed to wait for socket to become readable - {}", strerror(errno));
            connected_ = false;
            ret = MQ_ERR_SOCKET_RECV;
          } else if (waited == 0 && deadline_ms >= 0) {
            const int64_t after_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count();
            if (after_ms >= deadline_ms) {
              ret = MQ_ERR_SOCKET_TIMEOUT;
            }
          }
          continue;
        } else {
          const int recv_errno = errno;
          if (recv_errno == ECONNRESET || recv_errno == EPIPE || recv_errno == ETIMEDOUT) {
            LOG_INFO("Failed to receive data - {}", strerror(recv_errno));
          } else {
            LOG_ERROR("Failed to receive data - {}", strerror(recv_errno));
          }
          connected_ = false;  // Mark socket as disconnected
          ret = MQ_ERR_SOCKET_RECV;
        }
      } else if (received == 0) {
        // 读侧结束。先不要清 connected_：会话接管要在这之后还能写出 DISCONNECT。
        LOG_DEBUG("Connection closed by peer");
        ret = MQ_ERR_SOCKET;
      } else {
        len = received;
        ret = MQ_SUCCESS;
        break;  // Break after successful read
      }
    }
  }

  return ret;
}

int MQTTSocket::recv(mqtt::MQTTBuffer& buffer, int& len)
{
  if (len < 0) {
    LOG_ERROR("Invalid recv length: {}", len);
    return MQ_ERR_INVALID_ARGS;
  }

  if (len == 0) {
    return MQ_SUCCESS;
  }

  size_t old_size = buffer.size();
  size_t append_capacity = static_cast<size_t>(len);
  if (append_capacity > static_cast<size_t>(std::numeric_limits<size_t>::max() - old_size)) {
    LOG_ERROR("recv size overflow: old_size={}, append={}", old_size, append_capacity);
    return MQ_ERR_INVALID_ARGS;
  }

  size_t required = old_size + append_capacity;
  if (!buffer.reserve(required)) {
    LOG_ERROR("Failed to reserve MQTTBuffer for recv, required={}", required);
    return MQ_ERR_MEMORY_ALLOC;
  }

  int read_len = len;
  int ret = recv(reinterpret_cast<char*>(buffer.data() + old_size), read_len);
  if (MQ_FAIL(ret)) {
    return ret;
  }

  if (read_len > 0 && !buffer.resize(old_size + static_cast<size_t>(read_len))) {
    LOG_ERROR("Failed to resize MQTTBuffer after recv, old_size={}, read_len={}", old_size,
              read_len);
    return MQ_ERR_MEMORY_ALLOC;
  }

  len = read_len;
  return MQ_SUCCESS;
}

bool MQTTSocket::is_websocket_upgrade_request(int timeout_ms)
{
  bool ret = false;
  if (!connected_) {
    ret = false;
  } else {
    char peek_buffer[16] = {0};
    int fd = get_fd();
    if (fd < 0) {
      ret = false;
    } else {
      int poll_ret = mqtt::runtime::current_runtime().wait_readable(fd, timeout_ms);
      if (poll_ret <= 0) {
        ret = false;
      } else {
        ssize_t bytes = ::recv(fd, peek_buffer, sizeof(peek_buffer), MSG_PEEK | MSG_NOSIGNAL);
        if (bytes < 4) {
          ret = false;
        } else {
          ret = (peek_buffer[0] == 'G' && peek_buffer[1] == 'E' && peek_buffer[2] == 'T' &&
                 peek_buffer[3] == ' ');
        }
      }
    }
  }
  return ret;
}

int MQTTSocket::shutdown_write()
{
  int ret = MQ_SUCCESS;
  if (fd_ < 0) {
    ret = MQ_ERR_SOCKET;
  } else {
    if (::shutdown(fd_, SHUT_WR) != 0 && errno != ENOTCONN) {
      ret = MQ_ERR_SOCKET;
    }
    // 写路径看 connected_。排空用 ::recv，不走 MQTTSocket::recv。
    connected_ = false;
    graceful_close_pending_ = true;
  }
  return ret;
}

int MQTTSocket::drain_and_close(int max_wait_ms, size_t max_bytes)
{
  int ret = MQ_SUCCESS;
  if (fd_ < 0) {
    graceful_close_pending_ = false;
    ret = close();
  } else {
    char buf[4096];
    // 判定包过大时，读缓冲里已经取走的未解析字节不在套接字上。它们一样会被丢掉，
    // 和之后才到达、从套接字排空的字节加在一起。只算第一次读到的数据过不了整包阈值。
    size_t drained = buffered_unread_;
    buffered_unread_ = 0;
    const int bounded_ms = max_wait_ms > 0 ? max_wait_ms : 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(bounded_ms);
    while (true) {
      if (drained >= max_bytes) {
        break;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        break;
      }
      const ssize_t n = ::recv(fd_, buf, sizeof(buf), MSG_NOSIGNAL);
      if (n > 0) {
        drained += static_cast<size_t>(n);
        continue;
      }
      if (n == 0) {
        break;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        const auto now = std::chrono::steady_clock::now();
        int remaining = 0;
        if (now < deadline) {
          remaining = static_cast<int>(
              std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        }
        if (remaining <= 0) {
          break;
        }
        const int waited = mqtt::runtime::current_runtime().wait_readable(fd_, remaining);
        if (waited <= 0) {
          if (waited < 0) {
            ret = MQ_ERR_SOCKET_RECV;
          }
          break;
        }
        continue;
      }
      ret = MQ_ERR_SOCKET_RECV;
      break;
    }
    // 会话清理已经返回。能读到字节，说明 fd 没在 cleanup 里被关掉。
    if (drained > 0) {
      LOG_INFO("Drained {} unread bytes before close", drained);
    }
    // close() 在标志仍为真时不会释放 fd。
    graceful_close_pending_ = false;
    const int close_ret = close();
    if (ret == MQ_SUCCESS) {
      ret = close_ret;
    }
  }
  return ret;
}

int MQTTSocket::close()
{
  int ret = MQ_SUCCESS;
  // 会话清理和发送失败也会调用 close()。标志还在时不能关 fd，否则排空走不到，
  // 未读数据会在这里被丢掉。drain_and_close() 会先清掉标志再进来。
  if (!graceful_close_pending_ && fd_ >= 0) {
    if (connected_) {
      LOG_DEBUG("Closing connection to {}:{}", get_peer_addr(), get_peer_port());
    }
    // Wake duplicated send poll descriptors before closing the original fd.
    ::shutdown(fd_, SHUT_RDWR);
    ::close(fd_);
    fd_ = -1;
    connected_ = false;
    graceful_close_pending_ = false;
    sndbuf_ = 0;
    estimated_outq_ = -1;
  }
  return ret;
}

int MQTTSocket::set_nonblocking(bool nonblocking)
{
  int ret = MQ_SUCCESS;
  int flags = fcntl(fd_, F_GETFL, 0);

  if (flags < 0) {
    LOG_ERROR("Failed to get socket flags - {}", strerror(errno));
    ret = MQ_ERR_SOCKET;
  } else {
    flags = nonblocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    if (fcntl(fd_, F_SETFL, flags) < 0) {
      LOG_ERROR("Failed to set socket flags - {}", strerror(errno));
      ret = MQ_ERR_SOCKET;
    }
  }

  return ret;
}

int MQTTSocket::set_keepalive(bool keepalive, int idle, int interval, int count)
{
  int ret = MQ_SUCCESS;
  int optval = keepalive ? 1 : 0;

  if (setsockopt(fd_, SOL_SOCKET, SO_KEEPALIVE, &optval, sizeof(optval)) < 0) {
    LOG_ERROR("Failed to set SO_KEEPALIVE - {}", strerror(errno));
    ret = MQ_ERR_SOCKET;
  } else if (keepalive) {
    if (setsockopt(fd_, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle)) < 0) {
      LOG_ERROR("Failed to set TCP_KEEPIDLE - {}", strerror(errno));
      ret = MQ_ERR_SOCKET;
    } else if (setsockopt(fd_, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval)) < 0) {
      LOG_ERROR("Failed to set TCP_KEEPINTVL - {}", strerror(errno));
      ret = MQ_ERR_SOCKET;
    } else if (setsockopt(fd_, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count)) < 0) {
      LOG_ERROR("Failed to set TCP_KEEPCNT - {}", strerror(errno));
      ret = MQ_ERR_SOCKET;
    }
  }

  return ret;
}

int MQTTSocket::set_buffer_size(int rcvbuf, int sndbuf)
{
  int ret = MQ_SUCCESS;

  if (setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf)) < 0) {
    LOG_ERROR("Failed to set SO_RCVBUF - {}", strerror(errno));
    ret = MQ_ERR_SOCKET;
  } else if (setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) < 0) {
    LOG_ERROR("Failed to set SO_SNDBUF - {}", strerror(errno));
    ret = MQ_ERR_SOCKET;
  } else {
    sndbuf_ = 0;
    estimated_outq_ = -1;
  }

  return ret;
}

int MQTTSocket::set_reuse_addr(bool reuse)
{
  int ret = MQ_SUCCESS;
  int optval = reuse ? 1 : 0;

  if (setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &optval, sizeof(optval)) < 0) {
    LOG_ERROR("Failed to set SO_REUSEADDR - {}", strerror(errno));
    ret = MQ_ERR_SOCKET;
  }

  return ret;
}

int MQTTSocket::set_tcp_nodelay(bool nodelay)
{
  int ret = MQ_SUCCESS;
  int optval = nodelay ? 1 : 0;

  if (setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &optval, sizeof(optval)) < 0) {
    LOG_ERROR("Failed to set TCP_NODELAY - {}", strerror(errno));
    ret = MQ_ERR_SOCKET;
  }

  return ret;
}

std::string MQTTSocket::get_peer_addr() const
{
  return peer_addr_;
}

int MQTTSocket::get_peer_port() const
{
  return peer_port_;
}

bool MQTTSocket::set_peer_endpoint(const struct sockaddr* addr, socklen_t len)
{
  bool ret = false;
  peer_addr_.clear();
  peer_port_ = 0;
  if (!addr || len < static_cast<socklen_t>(sizeof(struct sockaddr_in))) {
    LOG_WARN("Unsupported socket peer address");
    ret = false;
  } else if (addr->sa_family != AF_INET) {
    LOG_WARN("Unsupported socket peer address");
    ret = false;
  } else {
    const struct sockaddr_in* in = reinterpret_cast<const struct sockaddr_in*>(addr);
    char address[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, &in->sin_addr, address, sizeof(address))) {
      LOG_WARN("Failed to format socket peer address - {}", strerror(errno));
      ret = false;
    } else {
      peer_addr_ = address;
      peer_port_ = ntohs(in->sin_port);
      ret = true;
    }
  }
  return ret;
}

bool MQTTSocket::update_peer_info()
{
  bool ret = false;
  struct sockaddr_in addr = {};
  socklen_t len = sizeof(addr);
  if (getpeername(fd_, (struct sockaddr*)&addr, &len) != 0) {
    LOG_WARN("Failed to get socket peer endpoint - {}", strerror(errno));
    ret = false;
  } else {
    ret = set_peer_endpoint(reinterpret_cast<struct sockaddr*>(&addr), len);
  }
  return ret;
}

int MQTTSocket::check_socket_error()
{
  int ret = MQ_SUCCESS;
  int error = 0;
  socklen_t len = sizeof(error);

  if (getsockopt(fd_, SOL_SOCKET, SO_ERROR, &error, &len) < 0) {
    LOG_ERROR("Failed to get socket error - {}", strerror(errno));
    ret = MQ_ERR_SOCKET;
  } else if (error != 0) {
    LOG_ERROR("Socket error: {}", strerror(error));
    ret = MQ_ERR_SOCKET;
  }

  return ret;
}

int MQTTSocket::create_tcp_socket(MQTTSocket*& out_sock)
{
  int ret = MQ_SUCCESS;
  MQTTSocket* sock = NULL;
  int fd = -1;

  if ((fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) < 0) {
    LOG_ERROR("Failed to create socket - {}", strerror(errno));
    ret = MQ_ERR_SOCKET;
  } else {
    // Use root allocator for socket allocation
    MQTTAllocator* root = MQ_MEM_MANAGER.get_root_allocator();
    if (!root) {
      LOG_ERROR("Failed to get root allocator");
      ret = MQ_ERR_SOCKET_ALLOC;
      ::close(fd);
    } else {
      sock = (MQTTSocket*)root->allocate(sizeof(MQTTSocket));
      if (MQ_ISNULL(sock)) {
        LOG_ERROR("Failed to allocate socket object");
        ret = MQ_ERR_SOCKET_ALLOC;
        ::close(fd);
      } else {
        new (sock) MQTTSocket(fd);
        out_sock = sock;
      }
    }
  }

  return ret;
}

void MQTTSocket::set_addr(const char* ip, const unsigned short port, struct sockaddr_in& addr)
{
  int n_ip = 0;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);

  if (!ip || '\0' == *ip || 0 == strcmp(ip, "0") || 0 == strcmp(ip, "0.0.0.0") ||
      0 == strcmp(ip, "*")) {
    n_ip = htonl(INADDR_ANY);
  } else {
    n_ip = inet_addr(ip);
  }
  addr.sin_addr.s_addr = n_ip;
}
