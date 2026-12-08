#include "mqtt_event_notifier.h"

#include <errno.h>
#include <stdint.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "mqtt_define.h"
#include "mqtt_runtime.h"

namespace mqtt {
namespace runtime {

EventNotifier::EventNotifier() : fd_(-1), armed_(false)
{
}

EventNotifier::~EventNotifier()
{
  destroy();
}

int EventNotifier::init()
{
  int ret = MQ_SUCCESS;
  if (fd_ < 0) {
    const int fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) {
      ret = MQ_ERR_INTERNAL;
    } else {
      fd_ = fd;
      armed_.store(false, std::memory_order_seq_cst);
    }
  }
  return ret;
}

void EventNotifier::destroy()
{
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

int EventNotifier::notify()
{
  int ret = MQ_SUCCESS;
  if (fd_ < 0) {
    ret = MQ_ERR_INVALID_ARGS;
  } else if (!armed_.exchange(true, std::memory_order_seq_cst)) {
    uint64_t one = 1;
    const long written = ::syscall(SYS_write, fd_, &one, sizeof(one));
    if (written < 0 && EAGAIN != errno) {
      ret = MQ_ERR_INTERNAL;
    }
  }
  return ret;
}

int EventNotifier::wait(int timeout_ms)
{
  int ret = MQ_SUCCESS;
  if (fd_ < 0) {
    ret = MQ_ERR_INVALID_ARGS;
  } else {
    const int wait_ret = current_runtime().wait_readable(fd_, timeout_ms);
    uint64_t value = 0;
    // 超时或计数器已被读空时，非阻塞读返回 EAGAIN，忽略。
    // 等待结果只由 wait_readable 决定。
    (void)::syscall(SYS_read, fd_, &value, sizeof(value));
    armed_.store(false, std::memory_order_seq_cst);
    if (0 == wait_ret) {
      ret = MQ_ERR_TIMEOUT;
    }
  }
  return ret;
}

}  // namespace runtime
}  // namespace mqtt
