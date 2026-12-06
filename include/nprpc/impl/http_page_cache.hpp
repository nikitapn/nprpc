// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#pragma once

#include <nprpc/impl/http_compression.hpp>
#include <nprpc/page_handler.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace nprpc::impl {

/// Parsed shared-cacheability directives from a PageResponse's Cache-Control.
struct PageCacheControl {
  bool cacheable = false;
  std::chrono::seconds ttl{0};
  std::chrono::seconds stale_while_revalidate{0};
};

/// Parse a response Cache-Control header for shared in-process caching
/// (RFC 9111). s-maxage takes precedence over max-age; private, no-store,
/// and no-cache forbid caching.
PageCacheControl parse_page_cache_control(std::string_view header) noexcept;

/// Returns true when a PageResponse is safe and eligible to store in the
/// shared page cache, populating @p out_cc with its TTL and SWR window.
bool is_page_response_cacheable(const PageResponse& page,
                                PageCacheControl& out_cc) noexcept;

/// Returns true when a request's Cache-Control header forbids serving from
/// cache (no-cache / no-store / max-age=0).
bool request_bypasses_page_cache(std::string_view cache_control) noexcept;

/// An immutable cached page response with lazy per-encoding compression.
/// Safe to share across threads and pin zero-copy in HTTP/3 streams.
class CachedPage
{
public:
  using Clock = std::chrono::steady_clock;

  struct EncodedVariant {
    ContentEncoding encoding = ContentEncoding::Identity;
    std::vector<uint8_t> data;
    std::string etag; // e.g. "\"a1b2c3-br\""
  };

  /// Build a CachedPage from a rendered PageResponse.
  static std::shared_ptr<CachedPage>
  create(PageResponse&& page,
         std::chrono::seconds ttl,
         std::chrono::seconds stale_while_revalidate,
         Clock::time_point now = Clock::now());

  unsigned status() const noexcept { return status_; }
  std::string_view content_type() const noexcept { return content_type_; }
  const std::vector<std::pair<std::string, std::string>>&
  headers() const noexcept
  {
    return headers_;
  }
  const uint8_t* data() const noexcept
  {
    return reinterpret_cast<const uint8_t*>(body_.data());
  }
  size_t size() const noexcept { return body_.size(); }
  std::string_view body_view() const noexcept { return body_; }
  std::string_view etag() const noexcept { return etag_; }
  bool compressible() const noexcept { return compressible_; }
  bool handler_set_encoding() const noexcept { return handler_set_encoding_; }

  Clock::time_point expires_at() const noexcept { return expires_at_; }
  Clock::time_point stale_until() const noexcept { return stale_until_; }

  /// Lazy pre-compressed variant for @p encoding, built once on first use.
  /// Returns nullptr if not compressible, too large, or compression does not
  /// shrink the payload.
  const EncodedVariant* encoded(ContentEncoding encoding) const;

  static constexpr size_t k_max_encoded_size = 8 * 1024 * 1024;

  /// Approximate memory footprint used for LRU accounting.
  size_t memory_usage() const noexcept { return memory_usage_; }

  /// Claim the singleflight refresh slot during stale-while-revalidate.
  /// Returns true to the first caller only.
  bool try_claim_revalidation() const noexcept
  {
    return !revalidating_.exchange(true, std::memory_order_acq_rel);
  }

private:
  CachedPage() = default;

  unsigned status_ = 200;
  std::string content_type_;
  std::vector<std::pair<std::string, std::string>> headers_;
  std::string body_;
  std::string etag_;
  bool compressible_ = false;
  bool handler_set_encoding_ = false;
  size_t memory_usage_ = 0;

  Clock::time_point expires_at_{};
  Clock::time_point stale_until_{};
  mutable std::atomic<bool> revalidating_{false};

  struct EncodedVariants {
    std::array<std::once_flag, k_compressed_encoding_count> once;
    std::array<std::optional<EncodedVariant>, k_compressed_encoding_count>
        variants;
  };
  mutable EncodedVariants encoded_{};
};

/// Thread-safe, byte-budgeted LRU cache for rendered PageHandler responses.
class HttpPageCache
{
public:
  using Clock = CachedPage::Clock;

  struct Stats {
    size_t entries = 0;
    size_t memory_bytes = 0;
    size_t max_memory_bytes = 0;
    uint64_t hits = 0;
    uint64_t stale_hits = 0;
    uint64_t misses = 0;
    uint64_t evictions = 0;
  };

  explicit HttpPageCache(size_t max_memory_bytes = 64 * 1024 * 1024);

  /// Look up a cached page by request target (path + optional "?query").
  /// Returns nullptr on miss, expiration, or when this caller is elected to
  /// refresh a stale-while-revalidate entry.
  std::shared_ptr<const CachedPage>
  get(std::string_view key, Clock::time_point now = Clock::now());

  /// Store or replace a cached page. No-op if the cache is disabled or the
  /// entry exceeds half of the cache budget.
  void put(std::string key, std::shared_ptr<CachedPage> page);

  /// Remove a single cached entry by exact target (e.g. "/article/tour").
  void invalidate(std::string_view target);

  /// Remove all cached entries whose key starts with @p prefix
  /// (e.g. "/article/").
  void invalidate_prefix(std::string_view prefix);

  /// Remove all cached entries.
  void clear();

  /// Update maximum memory budget in bytes. Setting 0 disables caching and
  /// clears all entries.
  void set_max_memory(size_t max_memory_bytes);

  size_t max_memory() const noexcept
  {
    return max_memory_bytes_.load(std::memory_order_relaxed);
  }

  Stats stats() const;

private:
  struct CacheEntry {
    std::shared_ptr<CachedPage> page;
    std::list<std::string>::iterator lru_it;
  };

  void evict_locked(size_t needed_bytes);

  mutable std::shared_mutex mutex_;
  std::unordered_map<std::string, CacheEntry> entries_;
  std::list<std::string> lru_;
  size_t current_memory_ = 0;
  std::atomic<size_t> max_memory_bytes_{0};

  mutable std::atomic<uint64_t> hits_{0};
  mutable std::atomic<uint64_t> stale_hits_{0};
  mutable std::atomic<uint64_t> misses_{0};
  mutable std::atomic<uint64_t> evictions_{0};
};

/// Global page cache singleton shared by HTTP/1.1 and HTTP/3 servers.
HttpPageCache& get_page_cache();

} // namespace nprpc::impl
