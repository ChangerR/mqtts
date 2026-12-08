#pragma once

#include <atomic>

namespace mqtt {
namespace runtime {

// 一个 notifier 只能有一个等待者：libco 同一线程同一 fd 只允许一个 co_poll 等待者。
//
// 调用顺序：
// - 生产者先在锁内入队，解锁后再 notify()。notify() 可从任意线程调用。
// - 消费者只在属主线程调用 wait()。wait() 返回时已清掉 armed_，再在锁内取走全部条目。
// 按这个顺序不会丢唤醒，只可能多一次假唤醒。
//
// notify/wait 使用 syscall(SYS_write/SYS_read)：eventfd 不在 libco 的 rpchook 表里。
// hook 版 read/write 最终也会退回系统调用，但可能先进入 hook 的 poll 分支。
class EventNotifier
{
 public:
  EventNotifier();
  ~EventNotifier();

  // eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)。重复 init 返回 MQ_SUCCESS。
  int init();
  // 关闭 fd。可重复调用。
  void destroy();
  // 任意线程。armed_ 已置位时不再写 eventfd。
  int notify();
  // 仅属主线程。被通知返回 MQ_SUCCESS，超时返回 MQ_ERR_TIMEOUT。
  // 即使 armed_ 已为 true 也会等待：这次 co_poll 是协程让出点。
  int wait(int timeout_ms);
  int get_fd() const { return fd_; }
  bool is_inited() const { return fd_ >= 0; }

 private:
  EventNotifier(const EventNotifier&);
  EventNotifier& operator=(const EventNotifier&);

  // 仅属主线程在 init/destroy 中写入。notify() 在 init() 返回之后、destroy() 之前只读。
  int fd_;
  // 跨线程共享。notify 与 wait 只以 memory_order_seq_cst 访问。
  std::atomic<bool> armed_;
};

}  // namespace runtime
}  // namespace mqtt
