// An HTTP/3 download that moves to a new socket and a fresh connection ID
// half-way, as a phone leaving Wi-Fi does. curl can't: it never migrates, and a
// relay that changes port (http3_router_rebinding_test.py) keeps the old ID.
//
// usage: http3_migration_client <port> <path> <output file> <migrate after bytes>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#if defined(OPENSSL_IS_BORINGSSL)
#include <ngtcp2/ngtcp2_crypto_boringssl.h>
#else
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#endif

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

namespace {

// Small, so the server still has most of the file to send when the client moves.
constexpr uint64_t kWindow = 512 * 1024;
constexpr auto kDeadline = std::chrono::seconds(15);

[[noreturn]] void fail(const std::string& what) {
  std::fprintf(stderr, "%s\n", what.c_str());
  std::exit(1);
}

ngtcp2_tstamp now() {
  return static_cast<ngtcp2_tstamp>(std::chrono::steady_clock::now().time_since_epoch() /
                                    std::chrono::nanoseconds(1));
}

std::string hex(const ngtcp2_cid& cid) {
  std::string out;
  char byte[3];
  for (size_t i = 0; i < cid.datalen; ++i) {
    std::snprintf(byte, sizeof(byte), "%02x", cid.data[i]);
    out += byte;
  }
  return out;
}

void random_cid(ngtcp2_cid* cid, size_t len) {
  cid->datalen = len;
  RAND_bytes(cid->data, static_cast<int>(len));
}

struct Outgoing {
  int64_t id = -1;
  std::string bytes;
  size_t sent = 0;
  bool fin = false;
  bool done = false;
};

struct Client {
  int fd = -1;
  sockaddr_in local{}, remote{};
  ngtcp2_conn* conn = nullptr;
  ngtcp2_crypto_conn_ref ref{};
  std::array<Outgoing, 2> streams; // Control stream, request.
  std::ofstream out;
  std::string unparsed;
  uint64_t body = 0;
  uint64_t frame_left = 0; // Of the DATA frame being read.
  bool finished = false;

  ngtcp2_path path() {
    return {{reinterpret_cast<sockaddr*>(&local), sizeof(local)},
            {reinterpret_cast<sockaddr*>(&remote), sizeof(remote)}, nullptr};
  }

  // The old socket goes first: after a real network change it is gone.
  void open_socket() {
    if (fd >= 0) close(fd);
    fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    sockaddr_in any{};
    any.sin_family = AF_INET;
    any.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, reinterpret_cast<sockaddr*>(&any), sizeof(any)) != 0) fail("bind");
    socklen_t len = sizeof(local);
    getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len);
  }

  void flush() {
    std::array<uint8_t, 1452> packet;
    for (;;) {
      Outgoing* next = nullptr;
      for (auto& s : streams)
        if (s.id >= 0 && !s.done) { next = &s; break; }
      ngtcp2_vec data{};
      if (next) {
        data.base = reinterpret_cast<uint8_t*>(next->bytes.data()) + next->sent;
        data.len = next->bytes.size() - next->sent;
      }
      ngtcp2_path_storage used;
      ngtcp2_path_storage_zero(&used);
      ngtcp2_pkt_info pi{};
      ngtcp2_ssize taken = -1;
      const auto n = ngtcp2_conn_writev_stream(
          conn, &used.path, &pi, packet.data(), packet.size(), &taken,
          next && next->fin ? NGTCP2_WRITE_STREAM_FLAG_FIN : NGTCP2_WRITE_STREAM_FLAG_NONE,
          next ? next->id : -1, &data, next ? 1 : 0, now());
      if (next && taken >= 0) {
        next->sent += static_cast<size_t>(taken);
        next->done = next->sent == next->bytes.size();
      }
      if (n < 0) fail(std::string("write: ") + ngtcp2_strerror(static_cast<int>(n)));
      if (n == 0) break;
      sendto(fd, packet.data(), static_cast<size_t>(n), 0, reinterpret_cast<sockaddr*>(&remote),
             sizeof(remote));
    }
    ngtcp2_conn_update_pkt_tx_time(conn, now());
  }

  // HTTP/3 frames: only the DATA matters, the headers are skipped.
  void on_response(const uint8_t* data, size_t len) {
    unparsed.append(reinterpret_cast<const char*>(data), len);
    size_t pos = 0;
    const auto varint = [&](size_t& at, uint64_t& value) {
      if (at >= unparsed.size()) return false;
      const auto first = static_cast<uint8_t>(unparsed[at]);
      const size_t size = size_t{1} << (first >> 6);
      if (at + size > unparsed.size()) return false;
      value = first & 0x3f;
      for (size_t i = 1; i < size; ++i) value = value << 8 | static_cast<uint8_t>(unparsed[at + i]);
      at += size;
      return true;
    };
    for (;;) {
      if (frame_left > 0) {
        const auto n = std::min<uint64_t>(frame_left, unparsed.size() - pos);
        if (n == 0) break;
        out.write(unparsed.data() + pos, static_cast<std::streamsize>(n));
        pos += n;
        body += n;
        frame_left -= n;
        continue;
      }
      size_t at = pos;
      uint64_t type, size;
      if (!varint(at, type) || !varint(at, size)) break;
      if (type == 0) {
        frame_left = size;
      } else {
        if (unparsed.size() - at < size) break;
        at += size;
      }
      pos = at;
    }
    unparsed.erase(0, pos);
  }
};

int on_stream_data(ngtcp2_conn* conn, uint32_t flags, int64_t id, uint64_t, const uint8_t* data,
                   size_t len, void* user, void*) {
  auto& client = *static_cast<Client*>(user);
  if (id == client.streams[1].id) {
    client.on_response(data, len);
    if (flags & NGTCP2_STREAM_DATA_FLAG_FIN) client.finished = true;
  }
  ngtcp2_conn_extend_max_stream_offset(conn, id, len);
  ngtcp2_conn_extend_max_offset(conn, len);
  return 0;
}

std::string request_frame(const std::string& path) {
  std::string headers("\0\0", 2);                                    // No dynamic table.
  headers += "\xd1\xd7";                                             // :method GET, :scheme https
  headers += std::string("\x50\x09") + "localhost";                  // :authority
  headers += '\x51';                                                 // :path
  headers += static_cast<char>(path.size());
  headers += path;
  return std::string{'\x01', static_cast<char>(headers.size())} + headers;
}

} // namespace

int main(int argc, char** argv) {
  if (argc != 5) return 2;
  const uint64_t migrate_after = std::stoull(argv[4]);

  Client client;
  client.out.open(argv[3], std::ios::binary);
  client.remote.sin_family = AF_INET;
  client.remote.sin_port = htons(static_cast<uint16_t>(std::stoi(argv[1])));
  client.remote.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  client.open_socket();

  SSL_CTX* ctx = SSL_CTX_new(TLS_client_method()); // No verification: the routing is under test.
#if defined(OPENSSL_IS_BORINGSSL)
  if (ngtcp2_crypto_boringssl_configure_client_context(ctx) != 0) fail("TLS context");
#endif
  SSL* ssl = SSL_new(ctx);
  SSL_set_tlsext_host_name(ssl, "localhost");
  SSL_set_alpn_protos(ssl, reinterpret_cast<const uint8_t*>("\x02h3"), 3);

  ngtcp2_callbacks callbacks{};
  callbacks.client_initial = ngtcp2_crypto_client_initial_cb;
  callbacks.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
  callbacks.encrypt = ngtcp2_crypto_encrypt_cb;
  callbacks.decrypt = ngtcp2_crypto_decrypt_cb;
  callbacks.hp_mask = ngtcp2_crypto_hp_mask_cb;
  callbacks.recv_stream_data = on_stream_data;
  callbacks.recv_retry = ngtcp2_crypto_recv_retry_cb;
  callbacks.rand = [](uint8_t* dest, size_t len, const ngtcp2_rand_ctx*) {
    RAND_bytes(dest, static_cast<int>(len));
  };
  callbacks.get_new_connection_id = [](ngtcp2_conn*, ngtcp2_cid* cid, uint8_t* token, size_t len, void*) {
    random_cid(cid, len);
    RAND_bytes(token, NGTCP2_STATELESS_RESET_TOKENLEN);
    return 0;
  };
  callbacks.update_key = ngtcp2_crypto_update_key_cb;
  callbacks.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
  callbacks.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
  callbacks.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
  callbacks.version_negotiation = ngtcp2_crypto_version_negotiation_cb;

  ngtcp2_settings settings;
  ngtcp2_settings_default(&settings);
  settings.initial_ts = now();
  ngtcp2_transport_params params;
  ngtcp2_transport_params_default(&params);
  params.initial_max_stream_data_bidi_local = kWindow;
  params.initial_max_stream_data_uni = kWindow;
  params.initial_max_data = kWindow;
  params.initial_max_streams_uni = 8;
  params.active_connection_id_limit = 7;

  ngtcp2_cid dcid, scid;
  random_cid(&dcid, 18);
  random_cid(&scid, 18);
  auto path = client.path();
  if (ngtcp2_conn_client_new(&client.conn, &dcid, &scid, &path, NGTCP2_PROTO_VER_V1, &callbacks,
                             &settings, &params, nullptr, &client) != 0)
    fail("ngtcp2_conn_client_new");

  client.ref.user_data = &client;
  client.ref.get_conn = [](ngtcp2_crypto_conn_ref* ref) { return static_cast<Client*>(ref->user_data)->conn; };
  SSL_set_app_data(ssl, &client.ref);
  SSL_set_connect_state(ssl);
#if defined(OPENSSL_IS_BORINGSSL)
  ngtcp2_conn_set_tls_native_handle(client.conn, ssl);
#else
  ngtcp2_crypto_ossl_ctx* ossl = nullptr;
  if (ngtcp2_crypto_ossl_ctx_new(&ossl, nullptr) != 0) fail("ngtcp2_crypto_ossl_ctx_new");
  ngtcp2_crypto_ossl_ctx_set_ssl(ossl, ssl);
  if (ngtcp2_crypto_ossl_configure_client_session(ssl) != 0) fail("TLS session");
  ngtcp2_conn_set_tls_native_handle(client.conn, ossl);
#endif

  client.streams[0].bytes = std::string("\x00\x04\x00", 3); // Control stream, empty SETTINGS.
  client.streams[1].bytes = request_frame(argv[2]);
  client.streams[1].fin = true;

  const auto give_up = std::chrono::steady_clock::now() + kDeadline;
  bool migrated = false;
  while (!client.finished) {
    if (std::chrono::steady_clock::now() > give_up)
      fail("timed out after " + std::to_string(client.body) + " bytes, " +
           (migrated ? "after" : "before") + " migrating");
    if (client.streams[1].id < 0 && ngtcp2_conn_get_handshake_completed(client.conn)) {
      ngtcp2_conn_open_uni_stream(client.conn, &client.streams[0].id, nullptr);
      ngtcp2_conn_open_bidi_stream(client.conn, &client.streams[1].id, nullptr);
    }
    if (!migrated && client.body >= migrate_after) {
      const auto before = hex(*ngtcp2_conn_get_dcid(client.conn));
      client.open_socket();
      path = client.path();
      const int rv = ngtcp2_conn_initiate_immediate_migration(client.conn, &path, now());
      if (rv != 0) fail(std::string("migrate: ") + ngtcp2_strerror(rv));
      const auto after = hex(*ngtcp2_conn_get_dcid(client.conn));
      if (before == after) fail("migrated on the old connection ID, which shows nothing");
      std::printf("%s %s\n", before.c_str(), after.c_str());
      migrated = true;
    }
    client.flush();

    const auto expiry = ngtcp2_conn_get_expiry(client.conn);
    const auto at = now();
    const int wait = expiry <= at ? 0 : static_cast<int>(std::min<uint64_t>((expiry - at) / 1'000'000 + 1, 100));
    pollfd ready{client.fd, POLLIN, 0};
    poll(&ready, 1, wait);
    std::array<uint8_t, 65536> packet;
    ssize_t n;
    // In small batches, so acknowledgements and the move are not held up.
    for (int i = 0; i < 32 && (n = recv(client.fd, packet.data(), packet.size(), 0)) > 0; ++i) {
      path = client.path();
      ngtcp2_pkt_info pi{};
      const int rv = ngtcp2_conn_read_pkt(client.conn, &path, &pi, packet.data(), static_cast<size_t>(n), now());
      if (rv != 0) fail(std::string("read: ") + ngtcp2_strerror(rv));
    }
    if (ngtcp2_conn_get_expiry(client.conn) <= now()) {
      const int rv = ngtcp2_conn_handle_expiry(client.conn, now());
      if (rv != 0) fail(std::string("expiry: ") + ngtcp2_strerror(rv));
    }
  }
  client.out.close();
  if (!migrated) fail("finished before migrating, which shows nothing");
}
