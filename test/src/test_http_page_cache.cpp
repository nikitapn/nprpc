// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#include <gtest/gtest.h>
#include <nprpc/impl/http_page_cache.hpp>

#include <chrono>
#include <string>

using namespace nprpc;
using namespace nprpc::impl;
using namespace std::chrono_literals;

TEST(HttpPageCacheControl, ParsesStandardDirectives)
{
  auto cc = parse_page_cache_control("public, max-age=120");
  EXPECT_TRUE(cc.cacheable);
  EXPECT_EQ(cc.ttl, 120s);
  EXPECT_EQ(cc.stale_while_revalidate, 0s);

  auto swr = parse_page_cache_control(
      "public, max-age=60, s-maxage=300, stale-while-revalidate=90");
  EXPECT_TRUE(swr.cacheable);
  EXPECT_EQ(swr.ttl, 300s); // s-maxage takes precedence over max-age
  EXPECT_EQ(swr.stale_while_revalidate, 90s);

  auto quoted = parse_page_cache_control("S-MaxAge=\"45\"");
  EXPECT_TRUE(quoted.cacheable);
  EXPECT_EQ(quoted.ttl, 45s);
}

TEST(HttpPageCacheControl, RejectsNonCacheableDirectives)
{
  EXPECT_FALSE(parse_page_cache_control("").cacheable);
  EXPECT_FALSE(parse_page_cache_control("private, max-age=60").cacheable);
  EXPECT_FALSE(parse_page_cache_control("no-store, max-age=60").cacheable);
  EXPECT_FALSE(parse_page_cache_control("no-cache, max-age=60").cacheable);
  EXPECT_FALSE(parse_page_cache_control("public, max-age=0").cacheable);
  EXPECT_FALSE(parse_page_cache_control("public, max-age=-5").cacheable);
}

TEST(HttpPageCacheControl, RequestBypass)
{
  EXPECT_FALSE(request_bypasses_page_cache(""));
  EXPECT_FALSE(request_bypasses_page_cache("max-age=60"));
  EXPECT_TRUE(request_bypasses_page_cache("no-cache"));
  EXPECT_TRUE(request_bypasses_page_cache("no-store"));
  EXPECT_TRUE(request_bypasses_page_cache("max-age=0"));
}

TEST(HttpPageCacheEligibility, ChecksStatusCookiesAndVary)
{
  PageCacheControl cc;

  PageResponse ok;
  ok.status = 200;
  ok.headers["Cache-Control"] = "public, max-age=60";
  ok.body = "<html>hello</html>";
  EXPECT_TRUE(is_page_response_cacheable(ok, cc));
  EXPECT_EQ(cc.ttl, 60s);

  // Set-Cookie must never be stored in shared cache.
  PageResponse with_cookie = ok;
  with_cookie.headers["Set-Cookie"] = "sid=secret; HttpOnly";
  EXPECT_FALSE(is_page_response_cacheable(with_cookie, cc));

  // Vary: Accept-Encoding is handled internally; other Vary values bypass.
  PageResponse vary_ae = ok;
  vary_ae.headers["Vary"] = "Accept-Encoding";
  EXPECT_TRUE(is_page_response_cacheable(vary_ae, cc));

  PageResponse vary_cookie = ok;
  vary_cookie.headers["Vary"] = "Accept-Encoding, Cookie";
  EXPECT_FALSE(is_page_response_cacheable(vary_cookie, cc));

  PageResponse vary_star = ok;
  vary_star.headers["Vary"] = "*";
  EXPECT_FALSE(is_page_response_cacheable(vary_star, cc));

  // 500 is not cacheable.
  PageResponse err = ok;
  err.status = 500;
  EXPECT_FALSE(is_page_response_cacheable(err, cc));
}

TEST(HttpPageCache, HitExpiryAndStaleWhileRevalidate)
{
  HttpPageCache cache(1024 * 1024);
  const auto t0 = CachedPage::Clock::now();

  PageResponse page;
  page.status = 200;
  page.headers["cache-control"] =
      "public, max-age=10, stale-while-revalidate=30";
  page.body = "<html>desktop tour</html>";

  cache.put("/article/desktop-tour",
            CachedPage::create(std::move(page), 10s, 30s, t0));

  // Fresh hit
  auto hit = cache.get("/article/desktop-tour", t0 + 5s);
  ASSERT_NE(hit, nullptr);
  EXPECT_EQ(hit->body_view(), "<html>desktop tour</html>");
  EXPECT_FALSE(hit->etag().empty());

  // Inside SWR window: first caller refreshes (gets nullptr), second gets stale
  EXPECT_EQ(cache.get("/article/desktop-tour", t0 + 15s), nullptr);
  auto stale = cache.get("/article/desktop-tour", t0 + 15s);
  ASSERT_NE(stale, nullptr);
  EXPECT_EQ(stale->body_view(), "<html>desktop tour</html>");

  // Past SWR window: expired miss
  EXPECT_EQ(cache.get("/article/desktop-tour", t0 + 45s), nullptr);
}

TEST(HttpPageCache, LazyEncodedVariantsAndEtagTagging)
{
  PageResponse page;
  page.status = 200;
  page.headers["content-type"] = "text/html; charset=utf-8";
  page.headers["etag"] = "\"v1\"";
  page.body = std::string(4096, 'A');

  auto cached = CachedPage::create(std::move(page), 60s, 0s);
  EXPECT_TRUE(cached->compressible());
  EXPECT_EQ(cached->etag(), "\"v1\"");

  const auto* br = cached->encoded(ContentEncoding::Brotli);
  ASSERT_NE(br, nullptr);
  EXPECT_LT(br->data.size(), cached->size());
  EXPECT_EQ(br->etag, "\"v1-br\"");
  // Subsequent call returns the exact same cached pointer (zero recompression)
  EXPECT_EQ(cached->encoded(ContentEncoding::Brotli), br);

  const auto* gz = cached->encoded(ContentEncoding::Gzip);
  ASSERT_NE(gz, nullptr);
  EXPECT_LT(gz->data.size(), cached->size());
  EXPECT_EQ(gz->etag, "\"v1-gzip\"");
}

TEST(HttpPageCache, InvalidationAndLruEviction)
{
  HttpPageCache cache(8192);
  const auto t0 = CachedPage::Clock::now();

  auto make_page = [&](size_t body_len) {
    PageResponse p;
    p.status = 200;
    p.body = std::string(body_len, 'x');
    return CachedPage::create(std::move(p), 60s, 0s, t0);
  };

  cache.put("/article/a", make_page(2000));
  cache.put("/article/b", make_page(2000));
  cache.put("/docs/c", make_page(2000));

  EXPECT_NE(cache.get("/article/a", t0), nullptr);
  EXPECT_NE(cache.get("/article/b", t0), nullptr);
  EXPECT_NE(cache.get("/docs/c", t0), nullptr);

  // Prefix invalidation
  cache.invalidate_prefix("/article/");
  EXPECT_EQ(cache.get("/article/a", t0), nullptr);
  EXPECT_EQ(cache.get("/article/b", t0), nullptr);
  EXPECT_NE(cache.get("/docs/c", t0), nullptr);

  // Exact invalidation
  cache.invalidate("/docs/c");
  EXPECT_EQ(cache.get("/docs/c", t0), nullptr);

  // LRU eviction when exceeding budget
  cache.put("/p1", make_page(3000));
  cache.put("/p2", make_page(3000));
  cache.put("/p3", make_page(3000)); // forces eviction of /p1
  EXPECT_EQ(cache.get("/p1", t0), nullptr);
  EXPECT_NE(cache.get("/p3", t0), nullptr);

  // Disabling cache via set_max_memory(0) clears entries
  cache.set_max_memory(0);
  EXPECT_EQ(cache.get("/p3", t0), nullptr);
  EXPECT_EQ(cache.stats().entries, 0u);
}
