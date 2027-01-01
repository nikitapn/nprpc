# npquicrouter

A lightweight SNI-based reverse proxy that routes both TLS (TCP) and QUIC (UDP) connections to backend services based on the hostname in the TLS ClientHello — without terminating TLS itself.

## How It Works

```
Client                npquicrouter              Backend(s)
  │──── TCP 443 ────►│ peek TLS ClientHello     │
  │                  │ extract SNI              │
  │                  │──── TCP splice ─────────►│ backend:port
  │                  │                          │
  │──── UDP 443 ────►│ decrypt QUIC Initial     │
  │                  │ extract SNI              │
  │                  │──── UDP forward ────────►│ backend:port
```

**TCP path:** The proxy accepts a TCP connection, reads enough of the first TLS record to extract the SNI from the ClientHello (without decrypting the handshake), then opens a TCP connection to the matched backend and splices data bidirectionally.

**UDP/QUIC path:** The proxy receives UDP datagrams, decrypts QUIC v1 Initial packets using the publicly-known key material derived from the DCID (RFC 9001 §5 — these keys are not secret), reassembles the CRYPTO stream if the ClientHello spans multiple packets, extracts the SNI, and forwards all subsequent datagrams for that client to the matched backend.

Both paths route transparently without terminating TLS or QUIC — the backend performs the actual TLS/QUIC handshake with the client.

## Features

- **Dual-transport** — handles TCP (TLS) and UDP (QUIC) on the same port (typically 443)
- **SNI-based routing** — per-hostname routing table with a configurable default fallback
- **HTTP → HTTPS redirect** — optional plaintext HTTP listener that returns `301` to `https://`
- **ACME HTTP-01 webroot** — the redirect listener can serve `/.well-known/acme-challenge/` from disk, so certbot renews every hostname centrally without the backends being involved
- **QUIC multi-worker** — multiple UDP worker threads with `SO_REUSEPORT` for parallel packet processing
- **eBPF QUIC dispatcher** — optional `SO_ATTACH_REUSEPORT_EBPF` program that pins Initial packets by DCID hash and short-header packets by the worker ID embedded in the server's SCID; ensures all packets of a connection stay on the same worker
- **SHM fast path** — when co-deployed with NPRPC HTTP/3 backends on the same machine, packets are exchanged over per-backend shared-memory lock-free ring buffers instead of loopback UDP sockets, preserving GSO batch metadata across the double-hop
- **Zero external config format** — single JSON file parsed with [glaze](https://github.com/stephenberry/glaze)
- **No TLS library dependency** — SNI extraction is pure byte parsing; QUIC Initial decryption uses OpenSSL EVP directly (no ngtcp2)
- **Graceful shutdown** — `SIGINT`/`SIGTERM` drain all io_contexts and join worker threads cleanly

## Configuration

All settings live in a single JSON file passed as the sole command-line argument.

```json
{
  "listen_address":        "0.0.0.0",
  "listen_tcp_port":       443,
  "listen_udp_port":       443,
  "http_redirect_port":    80,
  "acme_webroot":          "/var/www/acme",
  "default_tcp_backend":   "127.0.0.1:8443",
  "default_udp_backend":   "127.0.0.1:4433",
  "udp_session_timeout_sec": 120,
  "shm_egress_channel":    "",
  "num_workers":           1,
  "routes": [
    {
      "sni":         "app.example.com",
      "tcp_backend": "127.0.0.1:8443",
      "udp_backend": "127.0.0.1:4433",
      "shm_ingress_channel": "app_quic"
    },
    {
      "sni":         "blog.example.com",
      "tcp_backend": "127.0.0.1:9443",
      "udp_backend": "127.0.0.1:4434"
    }
  ]
}
```

| Field | Type | Default | Description |
|---|---|---|---|
| `listen_address` | string | `"0.0.0.0"` | Address to bind both TCP and UDP listeners |
| `listen_tcp_port` | uint16 | `443` | TCP (TLS) listen port |
| `listen_udp_port` | uint16 | `443` | UDP (QUIC) listen port |
| `http_redirect_port` | uint16 | `0` | If non-zero, listens on this port and returns `301 → https://` for all requests. Set to `80` for HTTP→HTTPS redirect. |
| `acme_webroot` | string | `""` | If non-empty, `GET`/`HEAD` on `/.well-known/acme-challenge/<token>` is served from `<acme_webroot>/.well-known/acme-challenge/<token>` instead of being redirected. Requires `http_redirect_port`. See [ACME HTTP-01](#acme-http-01). |
| `default_tcp_backend` | string | `""` | Fallback TCP backend (`host:port`) when no route matches the SNI. If empty, unmatched connections are dropped. |
| `default_udp_backend` | string | `""` | Fallback UDP backend (`host:port`). Same rules as `default_tcp_backend`. |
| `udp_session_timeout_sec` | int | `120` | Idle timeout for UDP sessions. Sessions idle longer than this are garbage-collected. |
| `udp_handshake_timeout_sec` | int | `10` | Idle timeout for UDP sessions that haven't finished a handshake. A session is created from a single Initial, which is easy to spoof. |
| `udp_max_sessions`, `udp_max_sessions_per_ip` | uint32 | `100000`, `2000` | Caps on UDP sessions. New clients over a cap are dropped. |
| `udp_max_pending`, `udp_max_pending_per_ip` | uint32 | `20000`, `256` | Caps on connections still waiting for a complete SNI. |
| `udp_new_initials_per_second`, `udp_new_initials_per_ip_per_second` | uint32 | `100000`, `500` | Rates of packets from unknown clients, checked before decrypting them. Bursts of twice the rate are allowed. |
| `tcp_max_connections`, `tcp_max_connections_per_ip` | uint32 | `50000`, `2000` | Caps on TCP connections. |
| `tcp_peek_timeout_sec` | int | `10` | How long a TCP connection may take to send its ClientHello. |
| `stats_interval_sec` | int | `60` | Period of the `[stats]` log line. |
| `stats_file` | string | `""` | Where to write the stats as JSON, for a monitor. See [Reading the stats from NPRPC Monitor](#reading-the-stats-from-nprpc-monitor). |
| `stats_file_interval_sec` | int | `5` | How often to write that file. |
| `geoip_csv` | string | `""` | Path of a DB-IP country CSV, which turns on `[countries]` lines. See [Countries](#countries). |
| `shm_egress_channel` | string | `""` | Shared-memory channel name for the egress (server→client) ring. See [SHM Fast Path](#shm-fast-path). Empty disables SHM egress. Used by every SHM route that does not name its own. |
| `shm_egress_ring_kib` | uint32 | `0` | Size of that ring in KiB. `0` = 32 MiB. |
| `num_workers` | int | `1` | Number of UDP worker threads. Values > 1 require `SO_REUSEPORT` support (Linux 3.9+). With eBPF enabled, each worker gets its own socket and the BPF program routes packets deterministically. |
| `routes` | array | `[]` | Ordered list of SNI → backend mappings. Each entry has `sni`, and optionally `tcp_backend`, `udp_backend`, and `shm_ingress_channel`. |

Routes are matched by exact string comparison against the SNI. The first match wins. If no route matches, the `default_*_backend` is used; if that is also unset, the connection/datagram is dropped.

Route fields:

| Field | Description |
|---|---|
| `sni` | Hostname to match (exact string). |
| `tcp_backend` | TCP backend (`host:port`). Optional — omit if the route is UDP-only. |
| `udp_backend` | UDP/QUIC backend (`host:port`). Optional — omit if the route is TCP-only. |
| `shm_ingress_channel` | SHM ingress channel name for this UDP backend (see [SHM Fast Path](#shm-fast-path)). Empty or absent = UDP mode for this route. |
| `shm_egress_channel` | This backend's own egress ring. Empty or absent = the top-level `shm_egress_channel`. |
| `shm_ingress_ring_kib`, `shm_egress_ring_kib` | Ring sizes in KiB. `0` or absent = 32 MiB. |

Give each backend its own egress ring. Backends write into an egress ring from
their own processes, and a writer killed between reserving a slot and
committing it (a `docker rm -f` at the wrong moment) leaves a slot the reader
waits on until the router restarts. On a shared ring that stops every
backend's HTTP/3; on its own ring, only the one that died, and that one is
restarting anyway. Sizes can be small. A site that answers GETs runs fine on
512 KiB in and 1 MiB out: QUIC's congestion window, not the ring, bounds what
is in flight. A 5 MB download over 512 KiB rings, on loopback where the
backend outpaces any real client, arrives intact.


For every limit, `0` means unlimited. "Per IP" means per IPv4 address or per IPv6 /64. The per-IP defaults are high because a carrier NAT can put many real clients behind one address, so lower them if your clients don't sit behind one.

The `[stats]` line reports current `sessions`, `pending` and `tcp`, then running totals of drops and timeouts by reason:

- `initial_undecryptable`: datagrams with no readable Initial. `initial_no_sni`: pending connections that expired before an SNI could be read. `no_route`: an SNI with no route.
- `bpf_routed` and `bpf_drops`: packets the eBPF program sent to a worker or dropped. These only appear with eBPF routing, which needs more than one worker and `CAP_BPF`.
- `site[sni]`: one entry per configured route, plus `default` for the default backends. QUIC: open and total sessions, client packets and bytes, drops because the ingress ring was full, then reply packets and bytes (UDP mode only; SHM replies are under `egress[ring]`, which sites can share). TCP: open and total connections, then bytes in and out. A client that moves address opens a new `active` session but doesn't add to `sessions`.
- `ingress[ring]`: bytes waiting in the ring over its size. If this stays high, the backend isn't keeping up.
- `egress[ring]`: the same for replies, then packets and bytes sent to clients, and send errors. A backend that finds this ring full drops the packet itself, so watch how full the ring gets.

## Countries

With `geoip_csv` set, each `[stats]` line is followed by one line per site with running totals by country, biggest first, up to 20 and then `other`:

```
[countries] site[example.com] quic=DE:120,US:87,ZZ:3 tcp=US:540,CN:310,DE:95
```

- `quic` counts clients that sent a short-header packet, which a real client only does after its handshake. The router can't verify the handshake, so a determined sender can still inflate this, but it is far closer to real visitors than `tcp`.
- `tcp` counts connections with a routed SNI, and includes scanners.
- These are connections, not visits. One visitor can open several, and a client that moves address isn't counted twice.
- `ZZ` is an address with no known country. Sites with no counts have no line.

Addresses are looked up when a connection is counted and never written down. Totals are cumulative and reset when the router restarts.

`update-geoip.sh [destination.csv]` installs the current [DB-IP Lite](https://db-ip.com/db/download/ip-to-country-lite) database. Run it monthly: the router notices a changed file within a minute and swaps tables without dropping connections. If a new file can't be read, it keeps the current one. DB-IP Lite is CC BY 4.0, so anything showing these results publicly must credit DB-IP with a link to https://db-ip.com. The table takes about 16 MB of memory and 135 ms to load, and a lookup about 80 ns.

## Reading the stats from NPRPC Monitor

The router has no RPC of its own, so one backend carries its stats. With `stats_file` set, the router writes everything in the `[stats]` and `[countries]` lines as JSON, including every country rather than the top 20. Set the file inside the shared-memory directory, which backend containers already mount. Give the path as the router sees it: under the systemd unit's `BindPaths`, that is `/dev/shm/router-stats.json`. It's replaced in one step, and its group can read it.

Then one backend adds it to its telemetry: `telemetry_router_stats_file(path)` in C++, or `telemetryRouterStatsFile(path)` in Swift. The file passes through as an opaque string, so a new router counter only needs the router and the monitor updated. NPRPC Monitor shows a Router section when that server is connected, and marks it stale if the router stops writing.

If that backend is down, the monitor can't see the router either, but the log still has the numbers.

## ACME HTTP-01

Because npquicrouter does not terminate TLS, it cannot answer an ACME
`tls-alpn-01` challenge — but it *does* own port 80, which makes it the natural
place to answer `http-01` for every hostname it routes.

Set `acme_webroot` to the directory you pass to certbot as `--webroot -w`:

```json
{
  "http_redirect_port": 80,
  "acme_webroot": "/var/www/acme"
}
```

With that set, the redirect listener special-cases exactly one path prefix:

| Request | Response |
|---|---|
| `GET /.well-known/acme-challenge/<token>` | `200` with the contents of `<acme_webroot>/.well-known/acme-challenge/<token>`, or `404` |
| everything else | `301` to `https://<host><path>` (unchanged) |

Tokens are validated against the base64url alphabet (`A-Za-z0-9-_`, max 255
chars) before being joined to the webroot, so a request can never escape the
challenge directory — `/`, `.` and NUL are all rejected by the charset check.

### certbot

Issue and renew each hostname with the same webroot. The router only reads the
directory, so nothing needs to be reloaded or restarted when certbot writes a
token:

```bash
certbot certonly --webroot -w /var/www/acme \
  -d site1.example.com \
  --deploy-hook '/usr/local/bin/nprpc-reload-certs site1'
```

The `--deploy-hook` is where the *backend* picks up the new certificate; see
[Certificate reload](../docs/CERTBOT.md) for the nprpc side.

npquicrouter runs as `www-data` in the sample unit, while certbot runs as
root, so make the webroot readable by both:

```bash
install -d -o root -g www-data -m 0755 /var/www/acme
install -d -o root -g www-data -m 0755 /var/www/acme/.well-known
install -d -o root -g www-data -m 0775 /var/www/acme/.well-known/acme-challenge
```


## Usage

```
npquicrouter [--debug] <config.json>
```

The optional `--debug` / `-d` flag enables verbose per-packet logging to stderr, including QUIC DCID values, CRYPTO stream offsets, and hex dumps of assembled ClientHello data.

## Multi-Worker UDP (SO_REUSEPORT)

Setting `num_workers > 1` creates that many UDP sockets bound to the same address/port with `SO_REUSEPORT`. Each socket runs its own `io_context` in a dedicated thread, allowing parallel packet processing across CPU cores.

### eBPF Routing (Optional)

When built with libbpf, clang, and xxd available, npquicrouter compiles and loads the `quic_reuseport_router.bpf.c` program into the kernel. This BPF program attaches to the `SO_REUSEPORT` group and implements QUIC-aware worker selection:

- **Long-header (Initial/Handshake) packets** — hashes the first 4 bytes of the DCID to select a worker, ensuring all fragments of a single connection's ClientHello land on the same worker.
- **Short-header (1-RTT) packets** — reads `data[1]` of the packet, which contains the worker ID embedded by the backend into the server's SCID (`cid->data[0]` in the HTTP/3 server). This guarantees post-handshake packets return to the same worker that handled the handshake.

Without the eBPF program, the kernel distributes packets using its own `SO_REUSEPORT` hash, which may spread packets from the same connection across multiple workers. The router handles this gracefully but with reduced efficiency.

The BPF program requires `cap_bpf` (or `CAP_SYS_ADMIN` on older kernels):

```bash
sudo setcap cap_net_bind_service,cap_bpf+ep /usr/local/bin/npquicrouter
```

At shutdown, npquicrouter prints per-worker packet distribution and drop counts read from the BPF PERCPU_ARRAY maps:

```
[BPF] Router packet distribution:
  worker[0]: 12840
  worker[1]: 13102
  worker[2]: 12998
  worker[3]: 13060
  total routed: 52000
  dropped:      0
```

## SHM Fast Path

When npquicrouter and one or more NPRPC HTTP/3 backends run on the same machine, configure SHM channels to replace loopback UDP sockets with shared-memory lock-free ring buffers.

Two ring types are used:

| Ring | Direction | SHM name | Configured by |
|---|---|---|---|
| c2s (ingress) | npquicrouter → backend | `/nprpc_<route.shm_ingress_channel>_c2s` | `shm_ingress_channel` per route |
| s2c (egress) | backend → npquicrouter | `/nprpc_<shm_egress_channel>_s2c` | `shm_egress_channel` at top level |

Each UDP route that names a `shm_ingress_channel` gets its own independent ingress ring, so multiple backends on the same machine are all supported simultaneously. Routes without a `shm_ingress_channel` fall back to the normal per-session UDP socket path.

The egress ring is shared across all backends: backends write packets tagged with the real client `sockaddr`, so npquicrouter's egress reader can call `sendmsg()` directly without any lookup.

All rings are created by npquicrouter worker 0 at startup (stale rings from a previous run are removed first).

Removing a ring only unlinks its name: a backend that opened the old one keeps it mapped, reading a ring nothing writes and writing one nothing reads. NPRPC backends therefore check once a second which object each name points at and reattach when it changes, logging `SHM ingress '…' was recreated (npquicrouter restarted?) — reattached`. The router and its backends can be started and restarted in any order, and open QUIC connections survive a router restart. (Backends built against libnprpc before this change do not reattach: restart them after the router, or HTTP/3 goes silently dark while HTTPS keeps working.) With multiple UDP workers, workers 1..N-1 open the existing ingress rings as additional MPSC producers (multiple worker threads → one backend consumer per ring). Only worker 0 drains the egress ring.

Egress frames carry a `gso_segment_size` field. When set, the egress reader issues `sendmsg()` with a `UDP_SEGMENT` cmsg, preserving the GSO batch assembled by the backend across the double-hop and avoiding per-packet syscall overhead.

Default ring sizes: 32 MiB each (configurable via `kShmIngressRingSize` / `kShmEgressRingSize` in `quic_shm_channel.hpp`).

### Clients that change address

On SHM routes a QUIC connection survives its client getting a new address:

- **NAT rebinding**: the connection ID stays the same, and the router has learned it from the client's earlier packets.
- **A change of network** (Wi-Fi to mobile): the client switches to a connection ID the router has never seen, because the backend issued it inside an encrypted frame. The backend puts a server ID in every connection ID, and the router routes by that.

| Bytes of the connection ID | Content |
|---|---|
| 0 | HTTP/3 worker, read by the eBPF programs |
| 1–4 | Server ID: FNV-1a hash of `shm_ingress_channel` |
| 5–17 | Random |

Nothing needs configuring. If two channel names hash to the same ID, the router says so at startup. Backends built against an older libnprpc put no server ID in, so only NAT rebinding works for them.

A server ID is visible on the wire and proves nothing. The backend validates the new address before trusting it, and a client routed this way counts against `udp_new_initials_per_ip_per_second`, `udp_new_initials_per_second` and the session limits, as a new one would. `moved_clients` in the stats counts both cases, `server_id_routed` the second.

Routes without `shm_ingress_channel` go by client address only, so a client that moves has to reconnect.

### Example: two backends, both using SHM

```json
{
  "shm_egress_channel": "quic_edge",
  "routes": [
    { "sni": "app.example.com", "udp_backend": "127.0.0.1:4433", "shm_ingress_channel": "app_quic" },
    { "sni": "api.example.com", "udp_backend": "127.0.0.1:4434", "shm_ingress_channel": "api_quic" }
  ]
}
```

This creates three rings:
- `/nprpc_app_quic_c2s` — ingress for the `app` backend
- `/nprpc_api_quic_c2s` — ingress for the `api` backend
- `/nprpc_quic_edge_s2c` — shared egress from both backends back to clients

## Building

### In-Tree (nprpc dev build)

npquicrouter is included in the standard nprpc build when the parent `CMakeLists.txt` adds it via `add_subdirectory`. No extra flags needed — it picks up in-tree sources automatically.

```bash
cmake -S . -B .build_release -DCMAKE_BUILD_TYPE=Release
cmake --build .build_release --target npquicrouter -j$(nproc)
```

The eBPF feature is detected automatically. It requires `clang`, `xxd`, and `libbpf` (dev headers):

```bash
# Debian/Ubuntu
sudo apt install clang xxd libbpf-dev
```

### Standalone / VPS Deployment (Docker)

The `build-vps.sh` script builds a static-ish `npquicrouter` binary inside a Debian 12 container and extracts it to `npquicrouter/npquicrouter-linux-amd64`:

```bash
# Build only
./npquicrouter/build-vps.sh

# Build and deploy to a remote host via SSH
./npquicrouter/build-vps.sh deploy@my-vps.example.com
```

The deploy path:
1. Copies the binary to `/usr/local/bin/npquicrouter`
2. Installs a systemd unit at `/etc/systemd/system/npquicrouter.service`
3. Applies `cap_net_bind_service,cap_bpf+ep` file capabilities so the process can bind port 443 and load BPF programs without running as root

You can also build the Docker image manually from the repo root:

```bash
docker build -f npquicrouter/Dockerfile.debian12 -t npquicrouter:debian12 .
```

The Dockerfile uses a two-stage build: the `builder` stage compiles with GCC + Ninja + Boost 1.89 headers; the `runtime` stage produces a minimal Debian 12 slim image containing only the binary and `libssl3`.

> **Note:** The standalone build does not include eBPF support (libbpf is not present in the Dockerfile). For eBPF multi-worker routing on a VPS, build in-tree on the target system or extend the Dockerfile to install `libbpf-dev` and `clang`.

## Systemd Service

The `build-vps.sh` deploy path installs the following unit:

```ini
[Unit]
Description=NPRPC QUIC/TLS Router
After=network.target

[Service]
User=www-data
# The SHM rings shared with HTTP/3 backends live in a directory of their own,
# which is /dev/shm for this service and is mounted as /dev/shm into a backend
# container. A directory, not the ring files: a file bind mount pins the object
# it saw, and the rings are recreated every time this service starts.
# /etc/tmpfiles.d/npquicrouter.conf creates it at boot; it has to exist before
# the unit starts, since the namespace is set up even for ExecStartPre=+.
BindPaths=/dev/shm/npquicrouter:/dev/shm
ExecStart=/usr/local/bin/npquicrouter /etc/npquicrouter/config.json
Restart=on-failure
RestartSec=5

[Install]
WantedBy=multi-user.target
```

The directory must exist before the unit starts: with `BindPaths` set,
systemd builds the mount namespace even for an `ExecStartPre=+` command, so the
unit cannot create it itself. `build-vps.sh` installs a tmpfiles entry that
creates it at every boot:

```bash
echo 'd /dev/shm/npquicrouter 0770 www-data www-data -' | sudo tee /etc/tmpfiles.d/npquicrouter.conf
sudo systemd-tmpfiles --create /etc/tmpfiles.d/npquicrouter.conf
```

A backend in a container gets the rings by mounting the same directory as its
`/dev/shm`:

```bash
docker run -v /dev/shm/npquicrouter:/dev/shm --group-add "$(getent group www-data | cut -d: -f3)" ...
```

The group is what grants access. The router makes its rings 0660 and the
directory is 0770 `www-data`, so a container needs no capability to open the
rings or to create its own segments next to them. Root inside a container
started with `--cap-drop ALL` has no `CAP_DAC_OVERRIDE`, so without the group
it can do neither. Every NPRPC server creates a small segment of its own at
startup, a local listener, and sweeps the directory for segments whose owner
has died. Each segment records its owner's pid namespace, so a sweep leaves
alone what belongs to another container.

Not the ring files one by one. A bind mount of a file is fixed to the object
it named when the container started, the router recreates its rings each time
it starts, and a backend holding the old ones hears nothing. Through a
directory the backend sees the new rings and reattaches to them (see
[SHM Fast Path](#shm-fast-path)), so the router and the backend can restart in
either order.

Create `/etc/npquicrouter/config.json` with your routing config, then:

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now npquicrouter
```

After each binary update, re-apply capabilities (they are cleared on file replacement):

```bash
sudo setcap cap_net_bind_service,cap_bpf+ep /usr/local/bin/npquicrouter
sudo systemctl restart npquicrouter
```

## Dependencies

| Dependency | Required | Notes |
|---|---|---|
| Boost.Asio | Yes | Header-only; any modern version |
| OpenSSL | Yes | QUIC Initial key derivation (HKDF) and AES-128 header protection removal |
| libbpf | Optional | eBPF multi-worker routing; detected via pkg-config |
| clang | Optional | Compiles `quic_reuseport_router.bpf.c` at build time |
| xxd | Optional | Embeds the BPF object as a C header |
| [glaze](https://github.com/stephenberry/glaze) | Yes | JSON config parsing; included as a git submodule under `third_party/glaze` |

## Source Layout

```
npquicrouter/
├── src/
│   ├── main.cpp                      — Config, routing tables, TCP/UDP routers, main()
│   ├── quic_initial.hpp              — QUIC v1 Initial packet decryption (RFC 9001 §5)
│   ├── sni_parser.hpp                — TLS ClientHello SNI extraction (TCP + QUIC paths)
│   ├── quic_shm_channel.hpp          — SHM ring channel (ShmIngressWriter / ShmEgressReader)
│   └── quic_reuseport_router.bpf.c   — eBPF SO_REUSEPORT dispatcher
├── CMakeLists.txt                    — Build system; handles in-tree and standalone builds
├── Dockerfile.debian12               — Multi-stage Docker build for VPS deployment
└── build-vps.sh                      — Build + optional SSH deploy script
```
