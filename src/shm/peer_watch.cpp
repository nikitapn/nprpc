// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#include <nprpc/impl/peer_watch.hpp>

#if defined(__linux__)

#include <cerrno>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>

#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../logging.hpp"

#ifndef SYS_pidfd_open
# define SYS_pidfd_open 434 // the same number on every architecture
#endif

namespace nprpc::impl {

namespace {

uint64_t own_pid_ns() noexcept
{
  struct stat st {};
  if (::stat("/proc/self/ns/pid", &st) != 0)
    return 0;
  return static_cast<uint64_t>(st.st_ino);
}

class Watcher
{
public:
  // Leaked on purpose, thread and all: the watcher sleeps in epoll_wait for
  // the life of the process, and a static destructor that had to wake and
  // join it would run at exit in an order nothing here controls — after a
  // channel that still names it, say.
  static Watcher& instance()
  {
    static Watcher* w = new Watcher();
    return *w;
  }

  bool ok() const noexcept { return epfd_ >= 0; }

  uint64_t add(int pidfd, std::function<void()> on_exit)
  {
    std::lock_guard lock(mutex_);
    const uint64_t token = ++next_;
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u64 = token;
    if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, pidfd, &ev) != 0) {
      ::close(pidfd);
      return 0;
    }
    entries_.emplace(token, Entry{pidfd, std::move(on_exit)});
    return token;
  }

  void remove(uint64_t token)
  {
    std::lock_guard lock(mutex_);
    auto it = entries_.find(token);
    if (it == entries_.end())
      return; // already fired
    ::epoll_ctl(epfd_, EPOLL_CTL_DEL, it->second.pidfd, nullptr);
    ::close(it->second.pidfd);
    entries_.erase(it);
  }

private:
  struct Entry {
    int pidfd;
    std::function<void()> on_exit;
  };

  Watcher()
  {
    epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epfd_ < 0) {
      NPRPC_LOG_WARN("PeerWatch: epoll_create1 failed ({}); peers will be "
                     "polled",
                     std::strerror(errno));
      return;
    }
    std::thread([this] { run(); }).detach();
  }

  void run()
  {
    epoll_event events[16];
    for (;;) {
      const int n = ::epoll_wait(epfd_, events, 16, -1);
      if (n < 0) {
        if (errno == EINTR)
          continue;
        NPRPC_LOG_ERROR("PeerWatch: epoll_wait failed: {}",
                        std::strerror(errno));
        return;
      }
      for (int i = 0; i < n; ++i)
        fire(events[i].data.u64);
    }
  }

  // Under the lock, so that remove() returning means the callback is not
  // running: the channel it wakes is about to unmap the ring it would touch.
  void fire(uint64_t token)
  {
    std::lock_guard lock(mutex_);
    auto it = entries_.find(token);
    if (it == entries_.end())
      return;
    ::epoll_ctl(epfd_, EPOLL_CTL_DEL, it->second.pidfd, nullptr);
    ::close(it->second.pidfd);
    auto on_exit = std::move(it->second.on_exit);
    entries_.erase(it);
    if (on_exit)
      on_exit();
  }

  int epfd_ = -1;
  std::mutex mutex_;
  uint64_t next_ = 0;
  std::unordered_map<uint64_t, Entry> entries_;
};

} // namespace

uint64_t PeerWatch::watch(const ProcessIdentity& id,
                          std::function<void()> on_exit)
{
  if (!id.valid())
    return 0;
  // Another pid namespace: its pid names some other process here, or none.
  static const uint64_t ns = own_pid_ns();
  if (id.pid_ns != 0 && ns != 0 && id.pid_ns != ns)
    return 0;

  Watcher& w = Watcher::instance();
  if (!w.ok())
    return 0;

  const int pidfd = static_cast<int>(
      ::syscall(SYS_pidfd_open, static_cast<pid_t>(id.pid), 0u));
  if (pidfd < 0) {
    // ESRCH: already gone, which is an answer rather than a failure — but
    // reporting it needs the same thread and ordering as every other exit,
    // so let the caller's first poll find it.  Anything else (ENOSYS on an
    // old kernel) means this process cannot be watched here.
    return 0;
  }

  const uint64_t token = w.add(pidfd, std::move(on_exit));
  // The pid may have been recycled between the peer naming itself and the
  // open above, in which case the pidfd watches a stranger.  The identity's
  // start time catches that; checked after the add so that an exit between
  // the two cannot slip past both.
  if (token != 0 && !process_alive(id)) {
    w.remove(token);
    return 0;
  }
  return token;
}

void PeerWatch::unwatch(uint64_t token)
{
  if (token != 0)
    Watcher::instance().remove(token);
}

} // namespace nprpc::impl

#elif defined(__APPLE__)

#include <cerrno>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <sys/event.h>

#include "../logging.hpp"

namespace nprpc::impl {

namespace {

// The same as the Linux watcher, on a kqueue.  A kqueue holds one event per
// pid, so watches of the same process share it.
class Watcher
{
public:
  // Leaked on purpose, as on Linux.
  static Watcher& instance()
  {
    static Watcher* w = new Watcher();
    return *w;
  }

  bool ok() const noexcept { return kq_ >= 0; }

  uint64_t add(pid_t pid, std::function<void()> on_exit)
  {
    std::lock_guard lock(mutex_);
    auto& entries = by_pid_[pid];
    if (entries.empty() && !change(pid, EV_ADD | EV_ONESHOT)) {
      by_pid_.erase(pid);
      return 0;
    }
    const uint64_t token = ++next_;
    entries.emplace_back(token, std::move(on_exit));
    pid_of_.emplace(token, pid);
    return token;
  }

  void remove(uint64_t token)
  {
    std::lock_guard lock(mutex_);
    auto it = pid_of_.find(token);
    if (it == pid_of_.end())
      return; // already fired
    const pid_t pid = it->second;
    pid_of_.erase(it);
    auto& entries = by_pid_[pid];
    std::erase_if(entries, [token](const auto& e) { return e.first == token; });
    if (entries.empty()) {
      by_pid_.erase(pid);
      change(pid, EV_DELETE);
    }
  }

private:
  using Entry = std::pair<uint64_t, std::function<void()>>;

  Watcher()
  {
    kq_ = ::kqueue();
    if (kq_ < 0) {
      NPRPC_LOG_WARN("PeerWatch: kqueue failed ({}); peers will be polled",
                     std::strerror(errno));
      return;
    }
    std::thread([this] { run(); }).detach();
  }

  bool change(pid_t pid, uint16_t flags)
  {
    struct kevent ev;
    EV_SET(&ev, pid, EVFILT_PROC, flags, NOTE_EXIT, 0, nullptr);
    return ::kevent(kq_, &ev, 1, nullptr, 0, nullptr) == 0;
  }

  void run()
  {
    struct kevent events[16];
    for (;;) {
      const int n = ::kevent(kq_, nullptr, 0, events, 16, nullptr);
      if (n < 0) {
        if (errno == EINTR)
          continue;
        NPRPC_LOG_ERROR("PeerWatch: kevent failed: {}", std::strerror(errno));
        return;
      }
      for (int i = 0; i < n; ++i)
        fire(static_cast<pid_t>(events[i].ident));
    }
  }

  // Under the lock, so that remove() returning means the callback is not
  // running: the channel it wakes is about to unmap the ring it would touch.
  void fire(pid_t pid)
  {
    std::lock_guard lock(mutex_);
    auto node = by_pid_.extract(pid);
    if (node.empty())
      return;
    for (auto& [token, on_exit] : node.mapped()) {
      pid_of_.erase(token);
      if (on_exit)
        on_exit();
    }
  }

  int kq_ = -1;
  std::mutex mutex_;
  uint64_t next_ = 0;
  std::unordered_map<pid_t, std::vector<Entry>> by_pid_;
  std::unordered_map<uint64_t, pid_t> pid_of_;
};

} // namespace

uint64_t PeerWatch::watch(const ProcessIdentity& id,
                          std::function<void()> on_exit)
{
  if (!id.valid())
    return 0;

  Watcher& w = Watcher::instance();
  if (!w.ok())
    return 0;

  // Fails if the process is already gone; the caller's first poll finds that.
  const uint64_t token =
      w.add(static_cast<pid_t>(id.pid), std::move(on_exit));
  // The pid may have been recycled since the peer named itself.  Checked after
  // the add so that an exit between the two cannot slip past both.
  if (token != 0 && !process_alive(id)) {
    w.remove(token);
    return 0;
  }
  return token;
}

void PeerWatch::unwatch(uint64_t token)
{
  if (token != 0)
    Watcher::instance().remove(token);
}

} // namespace nprpc::impl

#else // no way to watch a process

namespace nprpc::impl {

uint64_t PeerWatch::watch(const ProcessIdentity&, std::function<void()>)
{
  return 0;
}

void PeerWatch::unwatch(uint64_t) {}

} // namespace nprpc::impl

#endif
