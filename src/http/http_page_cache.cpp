// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#include <nprpc/impl/http_page_cache.hpp>
#include <nprpc/impl/page_dispatch.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>

namespace nprpc::impl {

namespace {

std::string_view trim_ows(std::string_view sv) noexcept
{
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t'))
    sv.remove_prefix(1);
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t'))
    sv.remove_suffix(1);
  return sv;
}

bool iequals(std::string_view a, std::string_view b) noexcept
{
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    unsigned char ca = static_cast<unsigned char>(a[i]);
    unsigned char cb = static_cast<unsigned char>(b[i]);
    if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
    if (ca != cb) return false;
  }
  return true;
}

std::optional<int64_t> parse_delta_seconds(std::string_view val) noexcept
{
  val = trim_ows(val);
  if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
    val.remove_prefix(1);
    val.remove_suffix(1);
  }
  if (val.empty()) return std::nullopt;
  int64_t out = 0;
  auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), out);
  if (ec != std::errc{} || ptr != val.data() + val.size() || out < 0) {
    return std::nullopt;
  }
  return out;
}

std::string compute_body_etag(std::string_view body)
{
  // FNV-1a 64-bit hash + length, formatted as a strong quoted ETag.
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : body) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  char buf[40];
  std::snprintf(buf, sizeof(buf), "\"%llx-%zx\"",
                static_cast<unsigned long long>(h), body.size());
  return std::string(buf);
}

bool vary_header_allows_shared_cache(std::string_view vary) noexcept
{
  size_t pos = 0;
  while (pos < vary.size()) {
    auto comma = vary.find(',', pos);
    auto token = trim_ows(comma == std::string_view::npos
                              ? vary.substr(pos)
                              : vary.substr(pos, comma - pos));
    if (!token.empty()) {
      if (token == "*" || !iequals(token, "accept-encoding")) {
        return false;
      }
    }
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  return true;
}

} // namespace

PageCacheControl parse_page_cache_control(std::string_view header) noexcept
{
  PageCacheControl result;
  if (header.empty()) return result;

  bool forbidden = false;
  std::optional<int64_t> s_maxage;
  std::optional<int64_t> max_age;
  std::optional<int64_t> swr;

  size_t pos = 0;
  while (pos < header.size()) {
    auto comma = header.find(',', pos);
    auto part = trim_ows(comma == std::string_view::npos
                             ? header.substr(pos)
                             : header.substr(pos, comma - pos));

    if (!part.empty()) {
      auto eq = part.find('=');
      auto name = trim_ows(eq == std::string_view::npos ? part : part.substr(0, eq));
      auto val = eq == std::string_view::npos ? std::string_view{} : part.substr(eq + 1);

      if (iequals(name, "no-store") || iequals(name, "private") ||
          iequals(name, "no-cache")) {
        forbidden = true;
      } else if (iequals(name, "s-maxage")) {
        if (auto sec = parse_delta_seconds(val)) s_maxage = *sec;
      } else if (iequals(name, "max-age")) {
        if (auto sec = parse_delta_seconds(val)) max_age = *sec;
      } else if (iequals(name, "stale-while-revalidate")) {
        if (auto sec = parse_delta_seconds(val)) swr = *sec;
      }
    }

    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }

  if (forbidden) return result;

  int64_t ttl = 0;
  if (s_maxage) {
    ttl = *s_maxage;
  } else if (max_age) {
    ttl = *max_age;
  }

  if (ttl <= 0) return result;

  result.cacheable = true;
  result.ttl = std::chrono::seconds{ttl};
  if (swr && *swr > 0) {
    result.stale_while_revalidate = std::chrono::seconds{*swr};
  }
  return result;
}

bool is_page_response_cacheable(const PageResponse& page,
                                PageCacheControl& out_cc) noexcept
{
  out_cc = {};
  if (page.status != 200 && page.status != 301 && page.status != 308 &&
      page.status != 404) {
    return false;
  }

  std::string_view cc_value;
  for (const auto& [key, value] : page.headers) {
    if (iequals(key, "set-cookie")) {
      return false;
    }
    if (iequals(key, "vary")) {
      if (!vary_header_allows_shared_cache(value)) {
        return false;
      }
    }
    if (iequals(key, "cache-control")) {
      cc_value = value;
    }
  }

  if (cc_value.empty()) return false;
  out_cc = parse_page_cache_control(cc_value);
  return out_cc.cacheable && out_cc.ttl.count() > 0;
}

bool request_bypasses_page_cache(std::string_view cache_control) noexcept
{
  if (cache_control.empty()) return false;
  size_t pos = 0;
  while (pos < cache_control.size()) {
    auto comma = cache_control.find(',', pos);
    auto part = trim_ows(comma == std::string_view::npos
                             ? cache_control.substr(pos)
                             : cache_control.substr(pos, comma - pos));
    if (!part.empty()) {
      auto eq = part.find('=');
      auto name = trim_ows(eq == std::string_view::npos ? part : part.substr(0, eq));
      if (iequals(name, "no-store") || iequals(name, "no-cache")) {
        return true;
      }
      if (iequals(name, "max-age") && eq != std::string_view::npos) {
        if (auto sec = parse_delta_seconds(part.substr(eq + 1)); sec && *sec == 0) {
          return true;
        }
      }
    }
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  return false;
}

//==============================================================================
// CachedPage
//==============================================================================

std::shared_ptr<CachedPage>
CachedPage::create(PageResponse&& page,
                   std::chrono::seconds ttl,
                   std::chrono::seconds stale_while_revalidate,
                   Clock::time_point now)
{
  std::shared_ptr<CachedPage> entry(new CachedPage());
  entry->status_ = page.status;
  entry->content_type_ = "text/html; charset=utf-8";
  entry->headers_.reserve(page.headers.size());

  for (auto& [key, value] : page.headers) {
    auto name = to_lower_copy(key);
    if (name.empty() || name[0] == ':') continue;
    if (name == "content-length" || name == "transfer-encoding") continue;
    if (name == "content-type") {
      if (!value.empty()) entry->content_type_ = std::move(value);
      continue;
    }
    if (name == "etag") {
      if (!value.empty()) entry->etag_ = std::move(value);
      continue;
    }
    if (name == "vary") {
      // Managed explicitly when compressible so we never emit duplicate Vary.
      continue;
    }
    if (name == "content-encoding") {
      entry->handler_set_encoding_ = true;
    }
    entry->headers_.emplace_back(std::move(name), std::move(value));
  }

  entry->body_ = std::move(page.body);
  if (entry->etag_.empty()) {
    entry->etag_ = compute_body_etag(entry->body_);
  }

  entry->compressible_ = !entry->handler_set_encoding_ &&
                         entry->status_ != 204 && entry->status_ != 304 &&
                         is_compressible_content_type(entry->content_type_);

  entry->expires_at_ = now + ttl;
  entry->stale_until_ = entry->expires_at_ + stale_while_revalidate;

  size_t mem = sizeof(CachedPage) + entry->body_.size() +
               entry->content_type_.size() + entry->etag_.size();
  for (const auto& [k, v] : entry->headers_) {
    mem += k.size() + v.size();
  }
  entry->memory_usage_ = mem;
  return entry;
}

const CachedPage::EncodedVariant*
CachedPage::encoded(ContentEncoding encoding) const
{
  if (encoding == ContentEncoding::Identity || !compressible_ ||
      body_.empty() || body_.size() > k_max_encoded_size) {
    return nullptr;
  }

  const auto index = content_encoding_index(encoding);
  auto& slot = encoded_.variants[index];
  std::call_once(encoded_.once[index], [&] {
    auto compressed = compress_body(
        reinterpret_cast<const uint8_t*>(body_.data()), body_.size(), encoding,
        k_dynamic_compression_level);
    if (!compressed || compressed->size() >= body_.size()) return;

    std::string etag = etag_;
    const auto token = content_encoding_token(encoding);
    if (!etag.empty() && etag.back() == '"') {
      etag.insert(etag.size() - 1, "-");
      etag.insert(etag.size() - 1, token);
    } else {
      etag += "-";
      etag += token;
    }
    slot.emplace(
        EncodedVariant{encoding, std::move(*compressed), std::move(etag)});
  });

  return slot ? &*slot : nullptr;
}

//==============================================================================
// HttpPageCache
//==============================================================================

HttpPageCache::HttpPageCache(size_t max_memory_bytes)
    : max_memory_bytes_(max_memory_bytes)
{
}

std::shared_ptr<const CachedPage>
HttpPageCache::get(std::string_view key, Clock::time_point now)
{
  if (max_memory_bytes_.load(std::memory_order_relaxed) == 0) {
    return nullptr;
  }

  std::shared_lock lock(mutex_);
  auto it = entries_.find(std::string(key));
  if (it == entries_.end()) {
    misses_.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }

  const auto& page = it->second.page;
  if (now < page->expires_at()) {
    hits_.fetch_add(1, std::memory_order_relaxed);
    return page;
  }

  if (now < page->stale_until()) {
    // First caller refreshes; concurrent callers serve stale immediately.
    if (page->try_claim_revalidation()) {
      misses_.fetch_add(1, std::memory_order_relaxed);
      return nullptr;
    }
    stale_hits_.fetch_add(1, std::memory_order_relaxed);
    return page;
  }

  misses_.fetch_add(1, std::memory_order_relaxed);
  return nullptr;
}

void HttpPageCache::put(std::string key, std::shared_ptr<CachedPage> page)
{
  if (!page) return;
  const size_t limit = max_memory_bytes_.load(std::memory_order_relaxed);
  if (limit == 0) return;

  const size_t entry_mem = page->memory_usage();
  if (entry_mem > limit / 2) return;

  std::unique_lock lock(mutex_);
  auto existing = entries_.find(key);
  if (existing != entries_.end()) {
    current_memory_ -= existing->second.page->memory_usage();
    lru_.erase(existing->second.lru_it);
    entries_.erase(existing);
  }

  if (current_memory_ + entry_mem > limit) {
    evict_locked(current_memory_ + entry_mem - limit);
  }

  lru_.push_front(key);
  current_memory_ += entry_mem;
  entries_.emplace(std::move(key), CacheEntry{std::move(page), lru_.begin()});
}

void HttpPageCache::invalidate(std::string_view target)
{
  std::unique_lock lock(mutex_);
  auto it = entries_.find(std::string(target));
  if (it == entries_.end()) return;
  current_memory_ -= it->second.page->memory_usage();
  lru_.erase(it->second.lru_it);
  entries_.erase(it);
}

void HttpPageCache::invalidate_prefix(std::string_view prefix)
{
  std::unique_lock lock(mutex_);
  for (auto it = entries_.begin(); it != entries_.end();) {
    if (it->first.starts_with(prefix)) {
      current_memory_ -= it->second.page->memory_usage();
      lru_.erase(it->second.lru_it);
      it = entries_.erase(it);
    } else {
      ++it;
    }
  }
}

void HttpPageCache::clear()
{
  std::unique_lock lock(mutex_);
  entries_.clear();
  lru_.clear();
  current_memory_ = 0;
}

void HttpPageCache::set_max_memory(size_t max_memory_bytes)
{
  max_memory_bytes_.store(max_memory_bytes, std::memory_order_relaxed);
  std::unique_lock lock(mutex_);
  if (max_memory_bytes == 0) {
    entries_.clear();
    lru_.clear();
    current_memory_ = 0;
    return;
  }
  if (current_memory_ > max_memory_bytes) {
    evict_locked(current_memory_ - max_memory_bytes);
  }
}

HttpPageCache::Stats HttpPageCache::stats() const
{
  std::shared_lock lock(mutex_);
  return Stats{
      .entries = entries_.size(),
      .memory_bytes = current_memory_,
      .max_memory_bytes = max_memory_bytes_.load(std::memory_order_relaxed),
      .hits = hits_.load(std::memory_order_relaxed),
      .stale_hits = stale_hits_.load(std::memory_order_relaxed),
      .misses = misses_.load(std::memory_order_relaxed),
      .evictions = evictions_.load(std::memory_order_relaxed),
  };
}

void HttpPageCache::evict_locked(size_t needed_bytes)
{
  size_t freed = 0;
  while (freed < needed_bytes && !lru_.empty()) {
    const auto& oldest_key = lru_.back();
    auto it = entries_.find(oldest_key);
    if (it != entries_.end()) {
      const size_t mem = it->second.page->memory_usage();
      current_memory_ -= mem;
      freed += mem;
      entries_.erase(it);
      evictions_.fetch_add(1, std::memory_order_relaxed);
    }
    lru_.pop_back();
  }
}

HttpPageCache& get_page_cache()
{
  static HttpPageCache cache;
  return cache;
}

} // namespace nprpc::impl
