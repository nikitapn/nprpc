#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <signal.h>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include "stream_bench.hpp"
#include <nprpc_benchmark.hpp>
#include <nprpc_nameserver.hpp>

using namespace std::string_literals;
using namespace std::string_view_literals;

#define LOG_PREFIX "[benchmark_server] "

// Helper class to manage nameserver process
class NameserverManager
{
  pid_t nameserver_pid = -1;

public:
  bool start_nameserver()
  {
    // Fork a child process to run the nameserver
    nameserver_pid = fork();

    if (nameserver_pid == -1) {
      std::cerr << LOG_PREFIX "Failed to fork nameserver process" << std::endl;
      return false;
    } else if (nameserver_pid == 0) {
      // Child process - run the nameserver
      int log_fd = open("/tmp/npnameserver_out_err.log",
                        O_WRONLY | O_CREAT | O_TRUNC, 0644);
      if (log_fd >= 0) {
        dup2(log_fd, STDOUT_FILENO);
        dup2(log_fd, STDERR_FILENO);
        close(log_fd);
      }

      // Try to find npnameserver in the build directory
      execl("/home/nikita/projects/nprpc/.build_relwith_debinfo/npnameserver",
            "npnameserver", nullptr);
      execl("/home/nikita/projects/nprpc/.build_release/npnameserver",
            "npnameserver", nullptr);
      execl("/home/nikita/projects/nprpc/.build_debug/npnameserver",
            "npnameserver", nullptr);

      // If all fail, exit with error
      std::cerr << LOG_PREFIX "Failed to execute npnameserver" << std::endl;
      _exit(1);
    } else {
      // Parent process - wait a bit for nameserver to start
      std::this_thread::sleep_for(std::chrono::milliseconds(500));

      // Check if the child process is still alive
      int status;
      pid_t result = waitpid(nameserver_pid, &status, WNOHANG);
      if (result != 0) {
        std::cerr << LOG_PREFIX "Nameserver process failed to start"
                  << std::endl;
        nameserver_pid = -1;
        return false;
      }

      std::cout << LOG_PREFIX "Nameserver started with PID: " << nameserver_pid
                << std::endl;
      return true;
    }
  }

  void stop_nameserver()
  {
    if (nameserver_pid > 0) {
      // std::cout << LOG_PREFIX "Stopping nameserver with PID: " << nameserver_pid
                // << std::endl;
      kill(nameserver_pid, SIGTERM);

      // Wait for the process to terminate
      int status;
      waitpid(nameserver_pid, &status, 0);
      nameserver_pid = -1;
    }
  }

  ~NameserverManager() { stop_nameserver(); }
};

nprpc::Rpc* rpc;
nprpc::Poa* poa;
NameserverManager nameserver_manager;

class Environment
{
public:
  void SetUp()
  {
    // Start the nameserver first
    if (!nameserver_manager.start_nameserver()) {
      std::cerr << LOG_PREFIX "Failed to start nameserver process\n";
      std::exit(1);
    }

    try {
      // Use the new RpcBuilder API
      const bool use_epoll = ::getenv("NPRPC_EPOLL") != nullptr;
      const bool use_uring  = ::getenv("NPRPC_URING")  != nullptr;
      const char* http_root_dir = ::getenv("NPRPC_HTTP_ROOT_DIR");
      const char* shm_egress_env = ::getenv("NPRPC_BENCH_SHM_EGRESS");

      auto parse_port = [](const char* env, uint16_t fallback) -> uint16_t {
        if (env && *env) {
          long v = std::strtol(env, nullptr, 10);
          if (v > 0 && v < 65536) return static_cast<uint16_t>(v);
        }
        return fallback;
      };
      const uint16_t http_port = parse_port(::getenv("NPRPC_BENCH_HTTP_PORT"), 22223);
      const uint16_t quic_port = parse_port(::getenv("NPRPC_BENCH_QUIC_PORT"), 22225);
      // One worker needs no reuseport BPF program, and so no capabilities:
      // the way to run this server from a shell that cannot setcap.
      const uint16_t http3_workers =
          parse_port(::getenv("NPRPC_BENCH_HTTP3_WORKERS"), 8);
      // Warnings are how the HTTP/3 server reports SHM ring trouble (a ring
      // npquicrouter recreated, one that is not there yet); error-only hides
      // them, which is right for a benchmark and wrong for chasing those.
      const auto log_level = ::getenv("NPRPC_BENCH_LOG_WARN")
                                 ? nprpc::LogLevel::warn
                                 : nprpc::LogLevel::error;

      auto builder = nprpc::RpcBuilder()
                .set_log_level(log_level)
                .with_hostname("localhost")
                .shm_channel_sizes(16 * 1024 * 1024, 12 * 1024 * 1024)
                .enable_ssl_client_self_signed_cert("/home/nikita/projects/nprpc/certs/out/localhost.crt")
                .with_tcp(22222).with_epoll_if(use_epoll).with_uring_if(use_uring)
                .with_quic(quic_port)
                  .ssl("/home/nikita/projects/nprpc/certs/out/localhost.crt",
                       "/home/nikita/projects/nprpc/certs/out/localhost.key")
                .with_http(http_port)
                  .root_dir(http_root_dir && *http_root_dir
                        ? http_root_dir
                        : "/home/nikita/projects/nprpc/test/http")
                  .ssl("/home/nikita/projects/nprpc/certs/out/localhost.crt",
                       "/home/nikita/projects/nprpc/certs/out/localhost.key")
                  .enable_http3()
                  .http3_workers(http3_workers)
                  .max_websocket_message_size(12 * 1024 * 1024);

      // HTTP/1.1 keep-alive idle timeout in seconds; 0 disables keep-alive.
      if (const char* keep_alive = ::getenv("NPRPC_BENCH_HTTP_KEEPALIVE_SEC");
          keep_alive && *keep_alive)
        builder.keep_alive_timeout(
            std::chrono::seconds(std::strtoul(keep_alive, nullptr, 10)));
      // br/gzip/deflate for static files and pages, over HTTP/1.1 and HTTP/3.
      if (::getenv("NPRPC_BENCH_COMPRESSION"))
        builder.compression();
      // Static-file Cache-Control rules, "pattern=value;pattern=value", e.g.
      // "/assets/**=public, max-age=31536000, immutable;*.html=no-cache".
      if (const char* rules = ::getenv("NPRPC_BENCH_CACHE_CONTROL"); rules) {
        std::string_view rest = rules;
        while (!rest.empty()) {
          const auto rule = rest.substr(0, rest.find(';'));
          rest.remove_prefix(std::min(rest.size(), rule.size() + 1));
          if (const auto eq = rule.find('='); eq != std::string_view::npos)
            builder.cache_control(std::string(rule.substr(0, eq)),
                                  std::string(rule.substr(eq + 1)));
        }
      }
      // A rendered page at /page, for checking page responses end to end.
      if (::getenv("NPRPC_BENCH_PAGE"))
        builder.with_page_handler(
            [](const nprpc::PageRequest& req) -> std::optional<nprpc::PageResponse> {
              if (req.path != "/page") return std::nullopt;
              nprpc::PageResponse res;
              res.body = "<!doctype html><html><body>";
              for (int i = 0; i < 200; ++i)
                res.body += "<p>rendered paragraph " + std::to_string(i) + "</p>";
              res.body += "</body></html>";
              return res;
            });
      // QUIC idle timeout the HTTP/3 server announces, in milliseconds.
      if (const char* idle = ::getenv("NPRPC_BENCH_HTTP3_IDLE_MS"); idle && *idle)
        builder.http3_idle_timeout(
            std::chrono::milliseconds(std::strtoul(idle, nullptr, 10)));

      const char* shm_ingress_env = ::getenv("NPRPC_BENCH_SHM_INGRESS");
      if (shm_egress_env && *shm_egress_env)
        builder.shm_egress_channel(shm_egress_env,
                                   shm_ingress_env ? shm_ingress_env : shm_egress_env);

      rpc = builder.build();

      // Threads running the shared io_context: TCP, HTTP/1 and WebSocket
      // all run on them (HTTP/3 has its own workers). One keeps the RPC
      // benchmarks as they were; the HTTP shootout asks for more.
      rpc->start_thread_pool(parse_port(::getenv("NPRPC_BENCH_THREADS"), 1));

      // Use the new PoaBuilder API
      poa = rpc->create_poa()
                .with_max_objects(128)
                .with_lifespan(nprpc::PoaPolicy::Lifespan::Persistent)
                .build();

    } catch (nprpc::Exception& ex) {
      nameserver_manager.stop_nameserver();
      std::cerr << LOG_PREFIX "Failed to set up RPC environment: " << ex.what()
                << std::endl;
      std::exit(1);
    }
  }

  void TearDown()
  {
    if (rpc) {
      rpc->destroy();
    }
    // Stop the nameserver
    nameserver_manager.stop_nameserver();
  }
};

std::condition_variable cv;
std::mutex cv_m;
bool shutdown_requested = false;

class ServerControlImpl : public ::nprpc::benchmark::IServerControl_Servant
{
  void Shutdown() override
  {
    // std::cout << LOG_PREFIX "Shutdown requested" << std::endl;
    {
      std::lock_guard<std::mutex> lk(cv_m);
      shutdown_requested = true;
    }
    cv.notify_one();
  }
};

class BenchmarkServerImpl : public ::nprpc::benchmark::IBenchmark_Servant
{
  void Ping() override {}
  uint32_t Func1(uint32_t a, uint32_t b) override { return a + b; }
  void Func2(::nprpc::flat::Span<char> data) override {}

  ::nprpc::benchmark::Employee
  ProcessEmployee(::nprpc::benchmark::flat::Employee_Direct employee) override
  {
    nprpc::benchmark::Employee result;
    nprpc::benchmark::helper::assign_from_flat_ProcessEmployee_employee(
        employee, result);
    return result;
  }

  void ProcessLargeData(
      ::nprpc::flat::Span<uint8_t> data,
      ::nprpc::flat::Vector_Direct1<uint8_t> result) override
  {
    result.length(data.size());
    auto span = result();
    std::memcpy(span.data(), data.data(), data.size());
  }
};

#ifdef NPRPC_QUIC_ENABLED
class StreamBenchmarkImpl : public nprpc::benchmark::IStreamBenchmark_Servant
{
  using Writer = nprpc::StreamWriter<stream_bench::Bytes>;

  Writer Download(uint32_t chunk_kib) override
  {
    if (chunk_kib < 8 || chunk_kib > 1024 || (chunk_kib & (chunk_kib - 1)))
      co_return;
    const auto size = chunk_kib * 1024;
    for (uint32_t i = 0; i < stream_bench::download_bytes / size; ++i)
      co_yield stream_bench::Bytes(size, static_cast<uint8_t>(i));
  }

  static Writer updates()
  {
    for (uint32_t i = 0; i < stream_bench::update_count; ++i) {
      stream_bench::Bytes data(stream_bench::update_bytes);
      const auto sent = stream_bench::now_ns();
      std::memcpy(data.data(), &sent, sizeof(sent));
      co_yield std::move(data);
    }
  }

  Writer Updates() override
  {
    // Sleeping inside the generator would park the worker feeding Download.
    auto writer = updates();
    writer.set_interval(stream_bench::update_interval);
    return writer;
  }
};
#endif

int main(int argc, char** argv)
{
  Environment env;
  env.SetUp();

  constexpr auto flags = nprpc::ObjectActivationFlags::all;

  auto nameserver = rpc->get_nameserver("127.0.0.1");

  ServerControlImpl server_control;
  auto oid = poa->activate_object(&server_control, flags);
  nameserver->Bind(oid, "nprpc_server_control");

  BenchmarkServerImpl benchmark_server;
  oid = poa->activate_object(&benchmark_server, flags);
  nameserver->Bind(oid, "nprpc_benchmark");

#ifdef NPRPC_QUIC_ENABLED
  StreamBenchmarkImpl stream_server;
  oid = poa->activate_object(&stream_server, nprpc::ObjectActivationFlags::quic);
  nameserver->Bind(oid, "nprpc_stream_benchmark");
#endif

  // Capture interrupt signal to allow graceful shutdown
  signal(SIGINT, [](int signum) {
    std::cout << LOG_PREFIX "Interrupt signal (" << signum << ") received."
              << std::endl;
    {
      std::lock_guard<std::mutex> lk(cv_m);
      shutdown_requested = true;
    }
    cv.notify_one();
  });

  std::cout << LOG_PREFIX "NPRPC Benchmark Server is running" << std::endl;

  // Wait for shutdown signal from JavaScript client
  std::unique_lock<std::mutex> lk(cv_m);
  cv.wait(lk, [] { return shutdown_requested; });

  // std::cout << LOG_PREFIX "Server shutting down..." << std::endl;

  // Give some time for the client to receive the response
  std::this_thread::sleep_for(std::chrono::seconds(1));

  env.TearDown();

  return 0;
}
