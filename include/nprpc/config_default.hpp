// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#pragma once

// Shared default values for NPRPC configuration structures.
// Keep these macros in sync across the core C++ API and the Swift bridge.

#define NPRPC_DEFAULT_LOG_LEVEL_U32 3
#define NPRPC_DEFAULT_HTTP_MAX_REQUEST_BODY_SIZE 10'000
// How long an HTTP/1.1 connection may sit idle waiting for its next request.
// 0 closes the connection after every response.
#define NPRPC_DEFAULT_HTTP_KEEP_ALIVE_TIMEOUT_SEC 6
#define NPRPC_DEFAULT_HTTP_WEBSOCKET_COMPRESSION_ENABLED true
#define NPRPC_DEFAULT_HTTP_WEBSOCKET_MAX_MESSAGE_SIZE (2 * 1024 * 1024)
#define NPRPC_DEFAULT_HTTP_WEBTRANSPORT_MAX_MESSAGE_SIZE (2 * 1024 * 1024)
#define NPRPC_DEFAULT_HTTP_WEBSOCKET_MAX_ACTIVE_SESSIONS_PER_IP 0
#define NPRPC_DEFAULT_HTTP_WEBSOCKET_UPGRADES_PER_IP_PER_SECOND 0
#define NPRPC_DEFAULT_HTTP_WEBSOCKET_UPGRADES_BURST 0
#define NPRPC_DEFAULT_HTTP_WEBSOCKET_REQUESTS_PER_SESSION_PER_SECOND 0
#define NPRPC_DEFAULT_HTTP_WEBSOCKET_REQUESTS_BURST 0
#define NPRPC_DEFAULT_HTTP3_WORKER_COUNT 4
// QUIC max_idle_timeout the HTTP/3 server announces, in milliseconds. The
// connection closes after the shorter of this and the client's value passes
// with nothing sent. 0 announces none, leaving only the client's.
#define NPRPC_DEFAULT_HTTP3_IDLE_TIMEOUT_MS 30'000
// HTTP/1.1 and HTTP/3 response compression (br/gzip/deflate). Off unless asked for; bodies
// smaller than the minimum are sent as-is, since the coding overhead and the
// CPU are not worth it there.
#define NPRPC_DEFAULT_HTTP_COMPRESSION_ENABLED false
#define NPRPC_DEFAULT_HTTP_COMPRESSION_MIN_SIZE 256
// In-memory LRU budget for Cache-Control-eligible PageHandler responses.
// 0 disables page response caching.
#define NPRPC_DEFAULT_HTTP_PAGE_CACHE_MAX_BYTES (64 * 1024 * 1024)
#define NPRPC_DEFAULT_QUIC_MAX_CONNECTIONS 10000
#define NPRPC_DEFAULT_QUIC_MAX_CONNECTIONS_PER_IP 256
#define NPRPC_DEFAULT_QUIC_NEW_CONNECTIONS_PER_IP_PER_SECOND 50
#define NPRPC_DEFAULT_HTTP3_MAX_ACTIVE_CONNECTIONS_PER_IP 0
#define NPRPC_DEFAULT_HTTP3_MAX_NEW_CONNECTIONS_PER_IP_PER_SECOND 0
#define NPRPC_DEFAULT_HTTP3_MAX_NEW_CONNECTIONS_BURST 0
#define NPRPC_DEFAULT_HTTP_RPC_MAX_REQUESTS_PER_IP_PER_SECOND 0
#define NPRPC_DEFAULT_HTTP_RPC_MAX_REQUESTS_BURST 0
#define NPRPC_DEFAULT_HTTP_WEBTRANSPORT_CONNECTS_PER_IP_PER_SECOND 0
#define NPRPC_DEFAULT_HTTP_WEBTRANSPORT_CONNECTS_BURST 0
#define NPRPC_DEFAULT_HTTP_WEBTRANSPORT_REQUESTS_PER_SESSION_PER_SECOND 0
#define NPRPC_DEFAULT_HTTP_WEBTRANSPORT_REQUESTS_BURST 0
#define NPRPC_DEFAULT_HTTP_WEBTRANSPORT_STREAM_OPENS_PER_SESSION_PER_SECOND 0
#define NPRPC_DEFAULT_HTTP_WEBTRANSPORT_STREAM_OPENS_BURST 0
#define NPRPC_DEFAULT_WATCH_FILES false

// Shared-memory transport.  Every accepted client costs two rings of
// NPRPC_DEFAULT_SHM_RING_BUFFER_SIZE, and they are resident from the moment
// they are created rather than faulted in on use — so this number multiplies
// by the number of connected clients whether they say anything or not.
//
// 1 MiB suits what actually crosses a control plane: calls, replies and
// stream frames measured in tens or hundreds of bytes.  A server that ships
// whole images or documents through the ring wants a bigger one, and should
// say so with RpcBuilderBase::shm_channel_sizes rather than have everybody
// pay for it.
#define NPRPC_DEFAULT_SHM_RING_BUFFER_SIZE (1024 * 1024)
// Half a ring, so a full-sized message never has to wait for the ring to
// drain completely before it can be claimed.  Must stay below the ring size:
// a message the ring cannot hold can never be sent (see validation in
// SharedMemoryChannel).
#define NPRPC_DEFAULT_SHM_MAX_MESSAGE_SIZE (512 * 1024)
