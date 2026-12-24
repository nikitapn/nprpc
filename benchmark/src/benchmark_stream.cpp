// SPDX-License-Identifier: MIT
#include "common.hpp"
#include "stream_bench.hpp"

#include <benchmark/benchmark.h>
#include <nprpc/impl/quic_transport.hpp>

#include <algorithm>
#include <atomic>
#include <exception>
#include <stdexcept>
#include <thread>

namespace {
using namespace stream_bench;
using Server = nprpc::benchmark::StreamBenchmark;

auto connect_server()
{
  auto server = get_object<Server>("nprpc_stream_benchmark");
  if (!server || !server->select_endpoint() ||
      server->get_endpoint().type() != nprpc::EndPointType::Quic)
    throw std::runtime_error("Missing QUIC stream benchmark endpoint");
  return server;
}

void download(nprpc::ObjectPtr<Server>& server, uint32_t kib,
              std::atomic<int64_t>* received = nullptr)
{
  const uint32_t size = kib * 1024;
  uint32_t index = 0;
  for (const auto& chunk : server->Download(kib)) {
    const auto marker = static_cast<uint8_t>(index++);
    if (chunk.size() != size || chunk.front() != marker || chunk.back() != marker)
      throw std::runtime_error("Invalid or out-of-order download chunk");
    if (received) received->fetch_add(size, std::memory_order_relaxed);
  }
  if (index != download_bytes / size)
    throw std::runtime_error("Incomplete download");
}

void QuicDownload(benchmark::State& state)
try {
  auto server = connect_server();
  for (auto _ : state)
    download(server, state.range(0));
  state.SetBytesProcessed(state.iterations() * download_bytes);
} catch (const std::exception& e) {
  state.SkipWithError(e.what());
}

BENCHMARK(QuicDownload)
    ->ArgName("KiB")->Arg(8)->Arg(32)->Arg(128)->Arg(512)->Arg(1024)
    ->UseRealTime()->Unit(benchmark::kMillisecond);

void QuicUpdates(benchmark::State& state, bool with_download)
try {
  auto server = connect_server();
  const auto& stats = nprpc::impl::quic_transport_stats();
  std::vector<double> delays;
  delays.reserve(update_count);
  int64_t total_bytes = 0;

  for (auto _ : state) {
    const auto before = stats.datagrams_received.load();
    std::atomic<int64_t> bytes{0};
    std::exception_ptr failure;
    const auto start = now_ns();
    auto updates = server->Updates();
    std::jthread bulk;
    if (with_download) {
      bulk = std::jthread([&](std::stop_token stop) {
        try {
          while (!stop.stop_requested())
            download(server, 128, &bytes);
        } catch (...) {
          failure = std::current_exception();
        }
      });
    }

    for (const auto& data : updates) {
      const auto arrival = now_ns();
      if (data.size() != update_bytes)
        throw std::runtime_error("Wrong game update size");
      int64_t sent;
      std::memcpy(&sent, data.data(), sizeof(sent));
      delays.push_back((arrival - sent) / 1000.0);
    }

    // Count only chunks received during the update stream. Finish checking
    // the last download outside that interval so it cannot dilute the result.
    const auto elapsed = now_ns() - start;
    const auto delivered = bytes.load();
    if (bulk.joinable()) {
      bulk.request_stop();
      bulk.join();
      if (failure) std::rethrow_exception(failure);
      if (!delivered) throw std::runtime_error("No concurrent download traffic");
    }
    if (stats.datagrams_received.load() == before)
      throw std::runtime_error("No QUIC DATAGRAM traffic observed");
    state.SetIterationTime(elapsed / 1e9);
    total_bytes += delivered;
  }

  const auto expected = state.iterations() * update_count;
  if (delays.empty() || delays.size() > static_cast<size_t>(expected))
    throw std::runtime_error("Unexpected number of game updates");
  std::sort(delays.begin(), delays.end());
  const auto percentile = [&](size_t p) {
    return delays[(delays.size() * p + 99) / 100 - 1];
  };
  state.counters["received"] = delays.size();
  state.counters["lost"] = expected - delays.size();
  state.counters["p50_us"] = percentile(50);
  state.counters["p95_us"] = percentile(95);
  state.counters["p99_us"] = percentile(99);
  if (with_download) state.SetBytesProcessed(total_bytes);
} catch (const std::exception& e) {
  state.SkipWithError(e.what());
}

BENCHMARK_CAPTURE(QuicUpdates, Idle, false)
    ->UseManualTime()->Unit(benchmark::kMillisecond);
BENCHMARK_CAPTURE(QuicUpdates, DuringDownload, true)
    ->UseManualTime()->Unit(benchmark::kMillisecond);

} // namespace
