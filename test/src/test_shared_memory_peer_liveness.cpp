// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT
//
// Peer-death detection for the shared memory transport.  A killed client
// leaves the rings mapped and silent, so the server can only notice by
// probing the peer: the graceful detach flag first, then whether the client
// process still exists.

#include <gtest/gtest.h>

#include <nprpc/impl/process_identity.hpp>
#include <nprpc/impl/shared_memory_channel.hpp>
#include <nprpc/impl/shared_memory_listener.hpp>

#include <boost/asio.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>
#include <csignal>
#include <ctime>
#include <string>
#include <thread>
#include <unistd.h>
#include <sys/wait.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif

using namespace nprpc::impl;

namespace {

std::string unique_listener_name(const char* tag)
{
  return std::string("test_liveness_") + tag + "_" +
         std::to_string(::getpid()) + "_" +
         std::to_string(std::time(nullptr));
}

// Poll `pred` until it holds or the deadline passes.
template <typename Pred>
bool wait_until(Pred pred, std::chrono::milliseconds timeout)
{
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred())
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return pred();
}

void write_all(int fd, const void* data, size_t size)
{
  const char* p = static_cast<const char*>(data);
  while (size > 0) {
    const ssize_t n = ::write(fd, p, size);
    if (n <= 0)
      return;
    p += n;
    size -= static_cast<size_t>(n);
  }
}

bool read_all(int fd, void* data, size_t size)
{
  char* p = static_cast<char*>(data);
  while (size > 0) {
    const ssize_t n = ::read(fd, p, size);
    if (n <= 0)
      return false;
    p += n;
    size -= static_cast<size_t>(n);
  }
  return true;
}

} // namespace

TEST(ProcessLiveness, CurrentProcessIsAliveAndIdentified)
{
  const auto self = current_process_identity();

  EXPECT_TRUE(self.valid());
  EXPECT_EQ(self.pid, static_cast<uint32_t>(::getpid()));
  EXPECT_TRUE(process_alive(self));
}

TEST(ProcessLiveness, UnknownPeerCountsAsAlive)
{
  // pid 0 means "peer never told us who it is" — reaping on that would kill
  // healthy sessions.
  EXPECT_TRUE(process_alive(ProcessIdentity{}));
}

TEST(ProcessLiveness, KilledProcessIsDetected)
{
  int id_pipe[2];
  ASSERT_EQ(::pipe(id_pipe), 0);

  const pid_t child = ::fork();
  ASSERT_NE(child, -1);

  if (child == 0) {
    ::close(id_pipe[0]);
    const auto id = current_process_identity();
    write_all(id_pipe[1], &id, sizeof(id));
    ::close(id_pipe[1]);
    for (;;)
      ::pause();
    ::_exit(0);
  }

  ::close(id_pipe[1]);
  ProcessIdentity child_id{};
  ASSERT_TRUE(read_all(id_pipe[0], &child_id, sizeof(child_id)));
  ::close(id_pipe[0]);

  EXPECT_EQ(child_id.pid, static_cast<uint32_t>(child));
  EXPECT_TRUE(process_alive(child_id));

  ASSERT_EQ(::kill(child, SIGKILL), 0);
  int status = 0;
  ASSERT_EQ(::waitpid(child, &status, 0), child);

  EXPECT_FALSE(process_alive(child_id));
}

TEST(ProcessLiveness, RecycledPidIsNotMistakenForThePeer)
{
  // Same pid, different start time: the original process is gone and an
  // unrelated one now wears its number.
  auto self = current_process_identity();
  ASSERT_NE(self.start_token, 0u)
      << "platform reports no process start time; pid reuse cannot be caught";

  self.start_token += 1;
  EXPECT_FALSE(process_alive(self));
}

// A client that closes its channel cleanly flags it, so the server sees the
// disconnect immediately instead of waiting for the process to exit.
TEST(SharedMemoryPeerLiveness, GracefulCloseIsDetected)
{
  boost::asio::io_context ioc;
  const auto listener_name = unique_listener_name("graceful");

  std::unique_ptr<SharedMemoryChannel> server_channel;
  SharedMemoryListener listener(
      ioc, listener_name, [&](std::unique_ptr<SharedMemoryChannel> channel) {
        server_channel = std::move(channel);
      });
  listener.start();

  auto client_channel = connect_to_shared_memory_listener(ioc, listener_name);
  ASSERT_TRUE(wait_until([&] { return server_channel != nullptr; },
                         std::chrono::seconds(5)));

  EXPECT_TRUE(server_channel->peer_alive());

  client_channel.reset(); // graceful close

  EXPECT_FALSE(server_channel->peer_alive());
}

// The case shared memory cannot see on its own: the client process is killed
// with the channel still mapped.  Nothing is written, nothing is closed —
// only the process probe catches it.
TEST(SharedMemoryPeerLiveness, KilledClientProcessIsDetected)
{
  const auto listener_name = unique_listener_name("killed");

  int to_child[2];
  int to_parent[2];
  ASSERT_EQ(::pipe(to_child), 0);
  ASSERT_EQ(::pipe(to_parent), 0);

  // Fork before any thread exists in this process: the child runs real
  // allocating code (mmap, shm_open), which is only safe if no other thread
  // could have been holding a lock at fork time.
  const pid_t child = ::fork();
  ASSERT_NE(child, -1);

  if (child == 0) {
    ::close(to_child[1]);
    ::close(to_parent[0]);

    char go = 0;
    if (!read_all(to_child[0], &go, 1))
      ::_exit(1);

    try {
      boost::asio::io_context child_ioc;
      // Never started reading and never closed: from here on this process
      // only exists, which is exactly what the server has to notice.
      auto channel =
          connect_to_shared_memory_listener(child_ioc, listener_name);
      const char ok = channel ? 'y' : 'n';
      write_all(to_parent[1], &ok, 1);
      for (;;)
        ::pause();
    } catch (...) {
      const char ok = 'n';
      write_all(to_parent[1], &ok, 1);
    }
    ::_exit(1);
  }

  ::close(to_child[0]);
  ::close(to_parent[1]);

  boost::asio::io_context ioc;
  std::unique_ptr<SharedMemoryChannel> server_channel;
  SharedMemoryListener listener(
      ioc, listener_name, [&](std::unique_ptr<SharedMemoryChannel> channel) {
        server_channel = std::move(channel);
      });
  listener.start();

  const char go = 'g';
  write_all(to_child[1], &go, 1);

  char connected = 0;
  ASSERT_TRUE(read_all(to_parent[0], &connected, 1)) << "child never connected";
  ASSERT_EQ(connected, 'y');
  ASSERT_TRUE(wait_until([&] { return server_channel != nullptr; },
                         std::chrono::seconds(5)));

  // The handshake told us who the client is.
  EXPECT_EQ(server_channel->peer_process().pid, static_cast<uint32_t>(child));
  EXPECT_TRUE(server_channel->peer_alive());

  ASSERT_EQ(::kill(child, SIGKILL), 0);
  int status = 0;
  ASSERT_EQ(::waitpid(child, &status, 0), child);

  EXPECT_FALSE(server_channel->peer_alive());

  ::close(to_child[1]);
  ::close(to_parent[0]);
}

// The mirror image: the client learns who the server is from the ring it
// reads (the server publishes its identity when it creates the rings), so a
// server that is killed is detected the same way.
TEST(SharedMemoryPeerLiveness, KilledServerProcessIsDetected)
{
  const auto listener_name = unique_listener_name("dead_server");

  int to_parent[2];
  ASSERT_EQ(::pipe(to_parent), 0);

  const pid_t server = ::fork();
  ASSERT_NE(server, -1);

  if (server == 0) {
    ::close(to_parent[0]);
    try {
      boost::asio::io_context server_ioc;
      std::unique_ptr<SharedMemoryChannel> accepted;
      SharedMemoryListener listener(
          server_ioc, listener_name,
          [&](std::unique_ptr<SharedMemoryChannel> channel) {
            accepted = std::move(channel);
          });
      listener.start();

      const char ok = 'y';
      write_all(to_parent[1], &ok, 1);
      for (;;)
        ::pause();
    } catch (...) {
      const char ok = 'n';
      write_all(to_parent[1], &ok, 1);
    }
    ::_exit(1);
  }

  ::close(to_parent[1]);
  char listening = 0;
  ASSERT_TRUE(read_all(to_parent[0], &listening, 1)) << "server never started";
  ASSERT_EQ(listening, 'y');

  boost::asio::io_context ioc;
  auto client_channel = connect_to_shared_memory_listener(ioc, listener_name);
  ASSERT_TRUE(client_channel != nullptr);

  // Learned from the ring the server produces into, not from a handshake.
  EXPECT_EQ(client_channel->peer_process().pid, static_cast<uint32_t>(server));
  EXPECT_TRUE(client_channel->peer_alive());

  ASSERT_EQ(::kill(server, SIGKILL), 0);
  int status = 0;
  ASSERT_EQ(::waitpid(server, &status, 0), server);

  EXPECT_FALSE(client_channel->peer_alive());

  ::close(to_parent[0]);
}

#if NPRPC_SHM_HAS_FUTEX

namespace {

#if defined(__APPLE__)

// No per-thread count here, so count for the whole process, whose other
// threads are asleep too.  The allowance is for the test's own sleeps; the old
// loop would have added at least 15.
constexpr long kIdleSwitches = 8;

long context_switches(const std::string&)
{
  task_events_info info{};
  mach_msg_type_number_t count = TASK_EVENTS_INFO_COUNT;
  if (::task_info(mach_task_self(), TASK_EVENTS_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS)
    return -1;
  return info.csw;
}

std::string start_and_find_reader(SharedMemoryChannel& channel)
{
  channel.start_reading();
  return "process";
}

#else

constexpr long kIdleSwitches = 2;

std::set<std::string> thread_ids()
{
  std::set<std::string> ids;
  for (const auto& e : std::filesystem::directory_iterator("/proc/self/task"))
    ids.insert(e.path().filename().string());
  return ids;
}

long context_switches(const std::string& tid)
{
  std::ifstream in("/proc/self/task/" + tid + "/status");
  std::string line;
  while (std::getline(in, line)) {
    if (line.rfind("voluntary_ctxt_switches:", 0) == 0)
      return std::stol(line.substr(line.find(':') + 1));
  }
  return -1;
}

// Starts reading on `channel` and returns the read thread's tid.
std::string start_and_find_reader(SharedMemoryChannel& channel)
{
  const auto before = thread_ids();
  channel.start_reading();
  for (int i = 0; i < 100; ++i) {
    for (const auto& id : thread_ids())
      if (!before.count(id))
        return id;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return {};
}

#endif

} // namespace

// A killed server is reported by the channel itself, promptly, without
// anybody asking: the read thread sleeps with no timeout, and the peer's
// exit is what wakes it.
TEST(SharedMemoryPeerLiveness, KilledServerWakesTheReader)
{
  const auto listener_name = unique_listener_name("wake_dead_server");

  int to_parent[2];
  ASSERT_EQ(::pipe(to_parent), 0);

  const pid_t server = ::fork();
  ASSERT_NE(server, -1);
  if (server == 0) {
    ::close(to_parent[0]);
    try {
      boost::asio::io_context server_ioc;
      std::unique_ptr<SharedMemoryChannel> accepted;
      SharedMemoryListener listener(
          server_ioc, listener_name,
          [&](std::unique_ptr<SharedMemoryChannel> channel) {
            accepted = std::move(channel);
          });
      listener.start();
      const char ok = 'y';
      write_all(to_parent[1], &ok, 1);
      for (;;)
        ::pause();
    } catch (...) {
      const char ok = 'n';
      write_all(to_parent[1], &ok, 1);
    }
    ::_exit(1);
  }

  ::close(to_parent[1]);
  char listening = 0;
  ASSERT_TRUE(read_all(to_parent[0], &listening, 1)) << "server never started";
  ASSERT_EQ(listening, 'y');

  boost::asio::io_context ioc;
  auto client = connect_to_shared_memory_listener(ioc, listener_name);
  ASSERT_TRUE(client != nullptr);

  std::atomic<bool> lost{false};
  client->on_data_received_view = [](const LockFreeRingBuffer::ReadView&) {};
  client->on_peer_lost = [&] { lost = true; };
  const auto reader = start_and_find_reader(*client);
  ASSERT_FALSE(reader.empty());

  // Idle: the reader should be asleep, not ticking.  The old loop woke ten
  // times a second here.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  const long before = context_switches(reader);
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  const long after = context_switches(reader);
  ASSERT_GE(before, 0);
  EXPECT_LE(after - before, kIdleSwitches) << "the idle read thread is still polling";

  ASSERT_EQ(::kill(server, SIGKILL), 0);
  int status = 0;
  ASSERT_EQ(::waitpid(server, &status, 0), server);

  // Well inside the 500 ms the probe would have taken.
  EXPECT_TRUE(wait_until([&] { return lost.load(); },
                         std::chrono::milliseconds(250)));

  client.reset();
  ::close(to_parent[0]);
}

// need_ticks() starts the periodic poll on an idle channel, and the poll
// stops again once it says it has nothing left — which is how a request's
// deadline is enforced without the reader ticking forever.
TEST(SharedMemoryPeerLiveness, PeriodicPollRunsOnlyWhileWanted)
{
  boost::asio::io_context ioc;
  const auto listener_name = unique_listener_name("ticks");

  std::unique_ptr<SharedMemoryChannel> server_channel;
  SharedMemoryListener listener(
      ioc, listener_name, [&](std::unique_ptr<SharedMemoryChannel> channel) {
        server_channel = std::move(channel);
      });
  listener.start();

  auto client = connect_to_shared_memory_listener(ioc, listener_name);
  ASSERT_TRUE(client != nullptr);

  std::atomic<int> polls{0};
  std::atomic<int> work{0};
  client->on_data_received_view = [](const LockFreeRingBuffer::ReadView&) {};
  client->on_periodic_poll = [&] {
    ++polls;
    return work.load() > 0 && --work > 0;
  };
  client->start_reading();

  // Nothing wanted: the reader sleeps and the poll does not run.  One run at
  // start-up is allowed — the first pass of the loop is always due.
  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  const int idle = polls.load();
  EXPECT_LE(idle, 1);

  // Three ticks' worth of work.
  work = 3;
  client->need_ticks();
  EXPECT_TRUE(wait_until([&] { return work.load() == 0; },
                         std::chrono::seconds(3)));
  const int done = polls.load();
  EXPECT_GE(done - idle, 3);

  // And quiet again.
  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  EXPECT_EQ(polls.load(), done);

  client.reset();
}

#endif

int main(int argc, char** argv)
{
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
