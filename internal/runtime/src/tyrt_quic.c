/* tyrt_quic.c - QUIC (RFC 9000) over UDP through ngtcp2, the C half of
 * lib/74_http3.teyru's Http3QuicFactory.
 *
 * There is no ngtcp2 header on many build machines and no reason to link
 * ngtcp2 at build time, so libngtcp2.so.16, libngtcp2_crypto_ossl.so.0 and
 * the small OpenSSL slice the TLS side needs (libssl.so.3 / libcrypto.so.3:
 * SSL_CTX and friends) are loaded with dlopen and every entry point used
 * here is resolved through a function pointer with a local declaration --
 * the tyrt_sqlite.c pattern, field for field. The ngtcp2 structures this
 * file fills in (callbacks, settings, transport parameters, path, packet
 * header) are copied field-for-field from ngtcp2 1.22.1's public headers
 * (lib/includes/ngtcp2/ngtcp2.h and ngtcp2_crypto.h upstream) because the
 * versioned constructors take them by pointer and their layout is the ABI.
 * A program therefore carries no link dependency on ngtcp2: if a library
 * is absent at run time, load fails once and every entry point turns that
 * into the named IOException its Teyru caller builds from quic_last_err --
 * never a crash and never a fake connection. On Windows there is no POSIX
 * dlopen here and the load fails by name, the same named rejection.
 *
 * Handles never reach Teyru code. ngtcp2_conn, SSL and SSL_CTX pointers
 * live in the connection registry below, keyed by the small integer ids
 * the Teyru side holds; an id of 0 is invalid and a closed entry is kept
 * (with its handles NULL) so a stale id answers an error instead of
 * reusing a freed slot. Stream state (received bytes, the write queue)
 * lives in per-connection stream objects owned by C: Teyru reads and
 * writes bytes through quic_stream_read / quic_stream_write, and quic_pump
 * is the only place UDP moves, driven by the Teyru side with poll slices.
 *
 * The TLS backend is ngtcp2's OpenSSL one (libngtcp2_crypto_ossl), which
 * drives OpenSSL 3.5's QUIC TLS API (SSL_set_quic_tls_cbs) under the
 * ngtcp2_crypto_*_cb callbacks. ALPN offers exactly "h3" (RFC 9114). The
 * client verifies the peer only when a trust certificate path is given
 * (it becomes the verify location); with none it does not verify, which
 * is the loopback-test shape and is named as such in lib/74, not hidden.
 *
 * One QUIC connection per registry entry, one UDP socket per connection.
 * The server entry binds its socket at creation and creates its ngtcp2
 * connection when the first acceptable Initial packet arrives (the
 * ngtcp2_accept seat), as the upstream examples/server.cc does; address
 * validation Retry is answered from the same seat, with a token from
 * ngtcp2_crypto_generate_retry_token2 (secret fixed in this file, a
 * loopback-grade choice -- a public server would rotate it).
 *
 * Session resumption and 0-RTT, the upstream ossl examples' shape
 * (examples/tls_client_context_ossl.cc, tls_client_session_ossl.cc,
 * client.cc, tls_server_context_ossl.cc in ngtcp2 1.22): a client given
 * a session file path loads the PEM SSL_SESSION stored there (if any),
 * enables QUIC early data on its SSL object, and decodes the stored
 * 0-RTT transport parameters (ngtcp2_conn_decode_and_set_0rtt_transport_params,
 * kept in "<session>.tp" beside the PEM) so ngtcp2 installs 0-RTT keys
 * and the Teyru side may open streams before the handshake completes.
 * SSL_CTX_sess_set_new_cb writes each new session ticket back to the
 * session file, and the handshake-completed callback re-encodes the
 * transport parameters. The server shares one SSL_CTX across the
 * sequential connections its entry serves (so its ticket keys survive),
 * sets SSL_CTX_set_max_early_data to UINT32_MAX, and installs the
 * session-ticket generate/decrypt callbacks that pin the negotiated
 * version in the ticket appdata. Early-data acceptance is OpenSSL's
 * verdict (SSL_get_early_data_status); on rejection this file calls
 * ngtcp2_conn_tls_early_data_rejected, which discards the early
 * streams in ngtcp2 -- lib/74 then refuses by name instead of
 * retransmitting (see its header). SSL_set_quic_tls_early_data_enabled
 * exists only in OpenSSL's own QUIC TLS API (3.5; the quictls lineage
 * names it too), so it is resolved optionally: without it a client
 * still resumes with a PSK but never offers early data.
 *
 * A server entry serves connections sequentially: a new Initial whose
 * SCID is not the current connection's peer SCID retires that
 * connection (keeping socket and SSL_CTX) and takes the new one. Retry
 * is answered only for the entry's first connection; later ones are
 * accepted without it, because a Retry would discard the client's
 * 0-RTT data and this server issues no NEW_TOKEN address tokens -- the
 * loopback-tradeoff counterpart of the fixed Retry secret above.
 * For the same reason the server sets SSL_OP_NO_ANTI_REPLAY (as
 * upstream's ossl server does): with anti-replay on, OpenSSL redeems
 * tickets from its stateful cache instead of the stateless decrypt
 * callback this server implements, and early data is refused.
 *
 * Client migration (ty_quic_migrate) swaps the connection's UDP
 * socket for a fresh ephemeral one and calls
 * ngtcp2_conn_initiate_immediate_migration; the server side needs no
 * code beyond what it already does (it re-reads the peer address
 * from every packet), and t374's third request proves the pair.
 */
/* The socket declarations, from the one header that names an operating system;
   defined before tyrt.h for the reason tyrt_nio.c gives: after it, the
   declarations arrive with struct sockaddr incomplete and every signature
   here disagrees with the platform layer's. */
#define TYPLAT_WANT_SOCKETS 1
#include "tyrt.h"

#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <time.h>
#if !defined(_WIN32)
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

/* ---- the slice of the ngtcp2 / ngtcp2-crypto-ossl / OpenSSL APIs --------
 * this file uses, declared locally (the structures are ngtcp2 1.22.1's,
 * trimmed of commentary; fields are in the header's order because the
 * versioned entry points copy them wholesale). */

typedef struct ngtcp2_conn ngtcp2_conn;
typedef struct ngtcp2_crypto_aead ngtcp2_crypto_aead;
typedef struct ngtcp2_crypto_aead_ctx ngtcp2_crypto_aead_ctx;
typedef struct ngtcp2_crypto_cipher ngtcp2_crypto_cipher;
typedef struct ngtcp2_crypto_cipher_ctx ngtcp2_crypto_cipher_ctx;
typedef struct ngtcp2_crypto_ossl_ctx ngtcp2_crypto_ossl_ctx;
typedef struct SSL SSL;
typedef struct SSL_CTX SSL_CTX;
typedef struct SSL_METHOD SSL_METHOD;
typedef struct SSL_SESSION SSL_SESSION;
typedef struct BIO BIO;

typedef int64_t tyq_ssize;
typedef uint64_t tyq_tstamp;
typedef uint64_t tyq_duration;

typedef enum {
  TYQ_ENC_INITIAL,
  TYQ_ENC_HANDSHAKE,
  TYQ_ENC_1RTT,
  TYQ_ENC_0RTT
} tyq_encryption_level;

typedef struct {
  size_t datalen;
  uint8_t data[20];
} tyq_cid;

typedef struct {
  uint8_t data[16];
} tyq_stateless_reset_token;

typedef struct {
  uint8_t data[8];
} tyq_path_challenge_data;

typedef struct {
  void *native_handle;
} tyq_rand_ctx;

typedef struct {
  struct sockaddr *addr;
  socklen_t addrlen;
} tyq_addr;

typedef struct {
  tyq_addr local;
  tyq_addr remote;
  void *user_data;
} tyq_path;

typedef struct {
  uint8_t *base;
  size_t len;
} tyq_vec;

typedef struct {
  uint8_t ecn;
} tyq_pkt_info;

typedef struct {
  tyq_cid dcid;
  tyq_cid scid;
  int64_t pkt_num;
  const uint8_t *token;
  size_t tokenlen;
  size_t pkt_numlen;
  size_t len;
  uint32_t version;
  uint8_t type;
  uint8_t flags;
} tyq_pkt_hd;

typedef struct {
  uint8_t stateless_reset_token[8];
} tyq_pkt_stateless_reset;

typedef struct {
  tyq_stateless_reset_token token;
  const uint8_t *data;
  size_t datalen;
} tyq_pkt_stateless_reset2;

typedef struct tyq_crypto_conn_ref tyq_crypto_conn_ref;
typedef ngtcp2_conn *(*tyq_get_conn_fn)(tyq_crypto_conn_ref *ref);
struct tyq_crypto_conn_ref {
  tyq_get_conn_fn get_conn;
  void *user_data;
};

/* The callback signatures this file assigns. The other fields of
   tyq_callbacks are plain function pointers of the right size: ngtcp2
   only ever calls a field the application set, and every field set here
   is set through its exact typedef below. */
typedef int (*tyq_simple_cb)(ngtcp2_conn *conn, void *user_data);
typedef int (*tyq_recv_client_initial_fn)(ngtcp2_conn *conn, const tyq_cid *dcid,
                                          void *user_data);
typedef int (*tyq_recv_crypto_data_fn)(ngtcp2_conn *conn, tyq_encryption_level level,
                                       uint64_t offset, const uint8_t *data,
                                       size_t datalen, void *user_data);
typedef int (*tyq_recv_retry_fn)(ngtcp2_conn *conn, const tyq_pkt_hd *hd,
                                 void *user_data);
typedef int (*tyq_encrypt_fn)(uint8_t *dest, const ngtcp2_crypto_aead *aead,
                              const ngtcp2_crypto_aead_ctx *aead_ctx,
                              const uint8_t *plaintext, size_t plaintextlen,
                              const uint8_t *nonce, size_t noncelen,
                              const uint8_t *aad, size_t aadlen);
typedef int (*tyq_decrypt_fn)(uint8_t *dest, const ngtcp2_crypto_aead *aead,
                              const ngtcp2_crypto_aead_ctx *aead_ctx,
                              const uint8_t *ciphertext, size_t ciphertextlen,
                              const uint8_t *nonce, size_t noncelen,
                              const uint8_t *aad, size_t aadlen);
typedef int (*tyq_hp_mask_fn)(uint8_t *dest, const ngtcp2_crypto_cipher *hp,
                              const ngtcp2_crypto_cipher_ctx *hp_ctx,
                              const uint8_t *sample);
typedef int (*tyq_recv_stream_data_fn)(ngtcp2_conn *conn, uint32_t flags,
                                       int64_t stream_id, uint64_t offset,
                                       const uint8_t *data, size_t datalen,
                                       void *user_data, void *stream_user_data);
typedef int (*tyq_stream_open_fn)(ngtcp2_conn *conn, int64_t stream_id,
                                  void *user_data);
typedef int (*tyq_stream_close_fn)(ngtcp2_conn *conn, uint32_t flags,
                                   int64_t stream_id, uint64_t app_error_code,
                                   void *user_data, void *stream_user_data);
typedef int (*tyq_stream_reset_fn)(ngtcp2_conn *conn, int64_t stream_id,
                                   uint64_t final_size, uint64_t app_error_code,
                                   void *user_data, void *stream_user_data);
typedef int (*tyq_extend_streams_fn)(ngtcp2_conn *conn, uint64_t max_streams,
                                     void *user_data);
typedef int (*tyq_extend_stream_data_fn)(ngtcp2_conn *conn, int64_t stream_id,
                                         uint64_t max_data, void *user_data,
                                         void *stream_user_data);
typedef void (*tyq_rand_fn)(uint8_t *dest, size_t destlen, const tyq_rand_ctx *ctx);
typedef int (*tyq_get_new_cid2_fn)(ngtcp2_conn *conn, tyq_cid *cid,
                                   tyq_stateless_reset_token *token,
                                   size_t cidlen, void *user_data);
typedef void (*tyq_delete_ctx_fn)(ngtcp2_conn *conn, void *ctx, void *user_data);
typedef int (*tyq_update_key_fn)(ngtcp2_conn *conn, uint8_t *rx_secret,
                                 uint8_t *tx_secret, ngtcp2_crypto_aead_ctx *rx_ctx,
                                 uint8_t *rx_iv, ngtcp2_crypto_aead_ctx *tx_ctx,
                                 uint8_t *tx_iv, const uint8_t *cur_rx_secret,
                                 const uint8_t *cur_tx_secret, size_t secretlen,
                                 void *user_data);
typedef int (*tyq_get_path_challenge2_fn)(ngtcp2_conn *conn,
                                          tyq_path_challenge_data *data,
                                          void *user_data);
typedef int (*tyq_version_negotiation_fn)(ngtcp2_conn *conn, uint32_t version,
                                          const tyq_cid *client_dcid,
                                          void *user_data);
typedef int (*tyq_recv_key_fn)(ngtcp2_conn *conn, tyq_encryption_level level,
                               void *user_data);
typedef int (*tyq_stop_sending_fn)(ngtcp2_conn *conn, int64_t stream_id,
                                   uint64_t app_error_code, void *user_data,
                                   void *stream_user_data);

typedef void (*tyq_any_fn)(void);

typedef struct {
  tyq_simple_cb client_initial;
  tyq_recv_client_initial_fn recv_client_initial;
  tyq_recv_crypto_data_fn recv_crypto_data;
  tyq_simple_cb handshake_completed;
  tyq_any_fn recv_version_negotiation;
  tyq_encrypt_fn encrypt;
  tyq_decrypt_fn decrypt;
  tyq_hp_mask_fn hp_mask;
  tyq_recv_stream_data_fn recv_stream_data;
  tyq_any_fn acked_stream_data_offset;
  tyq_stream_open_fn stream_open;
  tyq_stream_close_fn stream_close;
  tyq_any_fn recv_stateless_reset;
  tyq_recv_retry_fn recv_retry;
  tyq_extend_streams_fn extend_max_local_streams_bidi;
  tyq_extend_streams_fn extend_max_local_streams_uni;
  tyq_rand_fn rand;
  tyq_any_fn get_new_connection_id;
  tyq_any_fn remove_connection_id;
  tyq_update_key_fn update_key;
  tyq_any_fn path_validation;
  tyq_any_fn select_preferred_addr;
  tyq_stream_reset_fn stream_reset;
  tyq_extend_streams_fn extend_max_remote_streams_bidi;
  tyq_extend_streams_fn extend_max_remote_streams_uni;
  tyq_extend_stream_data_fn extend_max_stream_data;
  tyq_any_fn dcid_status;
  tyq_simple_cb handshake_confirmed;
  tyq_any_fn recv_new_token;
  tyq_delete_ctx_fn delete_crypto_aead_ctx;
  tyq_delete_ctx_fn delete_crypto_cipher_ctx;
  tyq_any_fn recv_datagram;
  tyq_any_fn ack_datagram;
  tyq_any_fn lost_datagram;
  tyq_any_fn get_path_challenge_data;
  tyq_stop_sending_fn stream_stop_sending;
  tyq_version_negotiation_fn version_negotiation;
  tyq_recv_key_fn recv_rx_key;
  tyq_recv_key_fn recv_tx_key;
  tyq_simple_cb tls_early_data_rejected;
  tyq_any_fn begin_path_validation;
  tyq_any_fn recv_stateless_reset2;
  tyq_get_new_cid2_fn get_new_connection_id2;
  tyq_any_fn dcid_status2;
  tyq_get_path_challenge2_fn get_path_challenge_data2;
} tyq_callbacks;

typedef void (*tyq_printf_fn)(void *user_data, const char *format, ...);
typedef void (*tyq_qlog_write_fn)(void *user_data, uint32_t flags, const void *data,
                                  size_t datalen);
typedef int32_t tyq_cc_algo;
typedef int32_t tyq_token_type;

typedef struct {
  tyq_qlog_write_fn qlog_write;
  tyq_cc_algo cc_algo;
  tyq_tstamp initial_ts;
  tyq_duration initial_rtt;
  tyq_printf_fn log_printf;
  size_t max_tx_udp_payload_size;
  const uint8_t *token;
  size_t tokenlen;
  tyq_token_type token_type;
  tyq_rand_ctx rand_ctx;
  uint64_t max_window;
  uint64_t max_stream_window;
  size_t ack_thresh;
  uint8_t no_tx_udp_payload_size_shaping;
  tyq_duration handshake_timeout;
  const uint32_t *preferred_versions;
  size_t preferred_versionslen;
  const uint32_t *available_versions;
  size_t available_versionslen;
  uint32_t original_version;
  uint8_t no_pmtud;
  uint32_t initial_pkt_num;
  const uint16_t *pmtud_probes;
  size_t pmtud_probeslen;
  uint64_t glitch_ratelim_burst;
  uint64_t glitch_ratelim_rate;
} tyq_settings;

typedef struct {
  tyq_cid cid;
  struct sockaddr_in ipv4;
  struct sockaddr_in6 ipv6;
  uint8_t ipv4_present;
  uint8_t ipv6_present;
  uint8_t stateless_reset_token[16];
} tyq_preferred_addr;

typedef struct {
  uint32_t chosen_version;
  const uint8_t *available_versions;
  size_t available_versionslen;
} tyq_version_info;

typedef struct {
  tyq_preferred_addr preferred_addr;
  tyq_cid original_dcid;
  tyq_cid initial_scid;
  tyq_cid retry_scid;
  uint64_t initial_max_stream_data_bidi_local;
  uint64_t initial_max_stream_data_bidi_remote;
  uint64_t initial_max_stream_data_uni;
  uint64_t initial_max_data;
  uint64_t initial_max_streams_bidi;
  uint64_t initial_max_streams_uni;
  tyq_duration max_idle_timeout;
  uint64_t max_udp_payload_size;
  uint64_t active_connection_id_limit;
  uint64_t ack_delay_exponent;
  tyq_duration max_ack_delay;
  uint64_t max_datagram_frame_size;
  uint8_t stateless_reset_token_present;
  uint8_t disable_active_migration;
  uint8_t original_dcid_present;
  uint8_t initial_scid_present;
  uint8_t retry_scid_present;
  uint8_t preferred_addr_present;
  uint8_t stateless_reset_token[16];
  uint8_t grease_quic_bit;
  tyq_version_info version_info;
  uint8_t version_info_present;
} tyq_transport_params;

typedef struct {
  int32_t type;
  uint64_t error_code;
  uint64_t frame_type;
  const uint8_t *reason;
  size_t reasonlen;
} tyq_ccerr;

/* Layout guards: the versioned constructors copy these wholesale, so a
   drifted field would corrupt the handshake silently. Sizes are
   ngtcp2 1.22.1's (NGTCP2_CALLBACKS_VERSION 3, SETTINGS 3, params 1). */
_Static_assert(sizeof(tyq_callbacks) == 360, "ngtcp2_callbacks layout");
_Static_assert(sizeof(tyq_settings) == 200, "ngtcp2_settings layout");
_Static_assert(sizeof(tyq_transport_params) == 344, "ngtcp2_transport_params layout");
_Static_assert(sizeof(tyq_pkt_hd) == 112, "ngtcp2_pkt_hd layout");
_Static_assert(sizeof(tyq_path) == 40, "ngtcp2_path layout");
_Static_assert(sizeof(tyq_cid) == 32, "ngtcp2_cid layout");
_Static_assert(sizeof(tyq_vec) == 16, "ngtcp2_vec layout");
_Static_assert(offsetof(tyq_transport_params, initial_max_stream_data_bidi_local) == 192, "tp bidi local offset");
_Static_assert(offsetof(tyq_transport_params, initial_max_data) == 216, "tp max data offset");
_Static_assert(offsetof(tyq_transport_params, initial_max_streams_bidi) == 224, "tp streams bidi offset");
_Static_assert(offsetof(tyq_transport_params, max_idle_timeout) == 240, "tp idle offset");
_Static_assert(offsetof(tyq_transport_params, stateless_reset_token) == 294, "tp reset token offset");
_Static_assert(offsetof(tyq_settings, initial_ts) == 16, "settings ts offset");
_Static_assert(offsetof(tyq_settings, no_pmtud) == 156, "settings no_pmtud offset");

/* ngtcp2 function pointers. */
typedef void (*tyq_settings_default_fn)(int version, tyq_settings *settings);
typedef void (*tyq_tp_default_fn)(int version, tyq_transport_params *params);
typedef int (*tyq_conn_client_new_fn)(ngtcp2_conn **pconn, const tyq_cid *dcid,
                                      const tyq_cid *scid, const tyq_path *path,
                                      uint32_t version, int cb_version,
                                      const tyq_callbacks *callbacks, int set_version,
                                      const tyq_settings *settings, int tp_version,
                                      const tyq_transport_params *params,
                                      const void *mem, void *user_data);
typedef int (*tyq_conn_server_new_fn)(ngtcp2_conn **pconn, const tyq_cid *dcid,
                                      const tyq_cid *scid, const tyq_path *path,
                                      uint32_t version, int cb_version,
                                      const tyq_callbacks *callbacks, int set_version,
                                      const tyq_settings *settings, int tp_version,
                                      const tyq_transport_params *params,
                                      const void *mem, void *user_data);
typedef void (*tyq_conn_del_fn)(ngtcp2_conn *conn);
typedef int (*tyq_read_pkt_fn)(ngtcp2_conn *conn, const tyq_path *path, int pi_version,
                               const tyq_pkt_info *pi, const uint8_t *pkt,
                               size_t pktlen, tyq_tstamp ts);
typedef tyq_ssize (*tyq_write_stream_fn)(ngtcp2_conn *conn, tyq_path *path,
                                         int pi_version, tyq_pkt_info *pi,
                                         uint8_t *dest, size_t destlen,
                                         tyq_ssize *pdatalen, uint32_t flags,
                                         int64_t stream_id, const tyq_vec *datav,
                                         size_t datavcnt, tyq_tstamp ts);
typedef tyq_ssize (*tyq_write_close_fn)(ngtcp2_conn *conn, tyq_path *path,
                                        int pi_version, tyq_pkt_info *pi,
                                        uint8_t *dest, size_t destlen,
                                        const tyq_ccerr *ccerr, tyq_tstamp ts);
typedef int (*tyq_open_stream_fn)(ngtcp2_conn *conn, int64_t *pstream_id,
                                  void *stream_user_data);
typedef int (*tyq_shutdown_stream_fn)(ngtcp2_conn *conn, uint32_t flags,
                                      int64_t stream_id, uint64_t app_error_code);
typedef void (*tyq_set_native_fn)(ngtcp2_conn *conn, void *native_handle);
typedef int (*tyq_set_stream_ud_fn)(ngtcp2_conn *conn, int64_t stream_id,
                                    void *stream_user_data);
typedef int (*tyq_get_bool_fn)(ngtcp2_conn *conn);
typedef tyq_tstamp (*tyq_get_expiry_fn)(ngtcp2_conn *conn);
typedef int (*tyq_handle_expiry_fn)(ngtcp2_conn *conn, tyq_tstamp ts);
typedef tyq_ssize (*tyq_encode_0rtt_tp_fn)(ngtcp2_conn *conn, uint8_t *dest,
                                          size_t destlen);
typedef int (*tyq_decode_0rtt_tp_fn)(ngtcp2_conn *conn, const uint8_t *data,
                                    size_t datalen);
typedef int (*tyq_conn_rejected_fn)(ngtcp2_conn *conn);
typedef uint32_t (*tyq_conn_version_fn)(ngtcp2_conn *conn);
typedef int (*tyq_initiate_migration_fn)(ngtcp2_conn *conn, const tyq_path *path,
                                         tyq_tstamp ts);
typedef int (*tyq_extend_stream_offset_fn)(ngtcp2_conn *conn, int64_t stream_id,
                                           uint64_t datalen);
typedef void (*tyq_extend_offset_fn)(ngtcp2_conn *conn, uint64_t datalen);
typedef int (*tyq_extend_streams_conn_fn)(ngtcp2_conn *conn, uint64_t n);
typedef int (*tyq_accept_fn)(tyq_pkt_hd *dest, const uint8_t *pkt, size_t pktlen);
typedef const char *(*tyq_strerror_fn)(int err);
typedef void (*tyq_ccerr_default_fn)(tyq_ccerr *ccerr);
typedef int (*tyq_get_tls_alert_fn)(ngtcp2_conn *conn);
typedef const tyq_ccerr *(*tyq_get_ccerr_fn)(ngtcp2_conn *conn);

/* ngtcp2_crypto_ossl function pointers. */
typedef int (*tyq_ossl_init_fn)(void);
typedef int (*tyq_ossl_ctx_new_fn)(ngtcp2_crypto_ossl_ctx **pctx, SSL *ssl);
typedef void (*tyq_ossl_ctx_del_fn)(ngtcp2_crypto_ossl_ctx *ctx);
typedef void (*tyq_ossl_ctx_set_ssl_fn)(ngtcp2_crypto_ossl_ctx *ctx, SSL *ssl);
typedef int (*tyq_ossl_configure_fn)(SSL *ssl);
typedef int (*tyq_crypto_retry_token2_fn)(uint8_t *token, const uint8_t *secret,
                                          size_t secretlen, uint32_t version,
                                          const struct sockaddr *addr, socklen_t len,
                                          const tyq_cid *scid, const tyq_cid *odcid,
                                          uint64_t ts);
typedef tyq_ssize (*tyq_crypto_write_retry_fn)(uint8_t *dest, size_t destlen,
                                               uint32_t version, const tyq_cid *dcid,
                                               const tyq_cid *scid,
                                               const tyq_cid *odcid,
                                               const uint8_t *token, size_t tokenlen);
typedef int (*tyq_crypto_reset_token_fn)(uint8_t *token, const uint8_t *secret,
                                         size_t secretlen, const tyq_cid *cid);

/* OpenSSL function pointers (libssl.so.3 / libcrypto.so.3). */
typedef const SSL_METHOD *(*tyq_method_fn)(void);
typedef SSL_CTX *(*tyq_ssl_ctx_new_fn)(const SSL_METHOD *method);
typedef void (*tyq_ssl_ctx_free_fn)(SSL_CTX *ctx);
typedef SSL *(*tyq_ssl_new_fn)(SSL_CTX *ctx);
typedef void (*tyq_ssl_free_fn)(SSL *ssl);
typedef int (*tyq_ssl_set_app_data_fn)(SSL *ssl, int index, void *data);
typedef long (*tyq_ssl_ctrl_fn)(SSL *ssl, int cmd, long larg, void *parg);
typedef long (*tyq_ssl_ctx_ctrl_fn)(SSL_CTX *ctx, int cmd, long larg, void *parg);
typedef int (*tyq_ssl_set_alpn_fn)(SSL *ssl, const unsigned char *protos,
                                   unsigned int len);
typedef int (*tyq_ssl_ctx_file_fn)(SSL_CTX *ctx, const char *file, int type);
typedef int (*tyq_ssl_ctx_check_key_fn)(SSL_CTX *ctx);
typedef int (*tyq_ssl_ctx_load_verify_fn)(SSL_CTX *ctx, const char *cafile,
                                          const char *capath);
typedef int (*tyq_rand_bytes_fn)(unsigned char *buf, int num);
typedef unsigned long (*tyq_err_get_fn)(void);
typedef const char *(*tyq_err_string_fn)(unsigned long err); /* ERR_reason_error_string */
typedef int (*tyq_alpn_select_fn)(SSL *ssl, unsigned char **out, unsigned char *outlen,
                                  const unsigned char *in, unsigned int inlen,
                                  void *arg);
typedef void (*tyq_ssl_set_state_fn)(SSL *ssl);
typedef void (*tyq_ssl_ctx_set_verify_fn)(SSL_CTX *ctx, int mode, void *callback);
typedef int (*tyq_ssl_ctx_set_sid_fn)(SSL_CTX *ctx, const unsigned char *sid, int len);
typedef void *(*tyq_ssl_get_app_data_fn)(SSL *ssl, int index);
typedef int (*tyq_ssl_set_session_fn)(SSL *ssl, SSL_SESSION *session);
typedef void (*tyq_ssl_session_free_fn)(SSL_SESSION *session);
typedef uint32_t (*tyq_ssl_session_max_early_fn)(SSL_SESSION *session);
typedef int (*tyq_ssl_set_quic_early_fn)(SSL *ssl, int enabled);
typedef int (*tyq_ssl_get_early_status_fn)(SSL *ssl);
typedef int (*tyq_new_session_cb_fn)(SSL *ssl, SSL_SESSION *session);
typedef void (*tyq_ctx_sess_new_fn)(SSL_CTX *ctx, tyq_new_session_cb_fn cb);
typedef BIO *(*tyq_bio_new_file_fn)(const char *filename, const char *mode);
typedef int (*tyq_bio_free_fn)(BIO *bio);
typedef int (*tyq_pem_write_session_fn)(BIO *bio, SSL_SESSION *session);
typedef SSL_SESSION *(*tyq_pem_read_session_fn)(BIO *bio, SSL_SESSION **session,
                                                int cb, void *u);
typedef int (*tyq_ctx_set_max_early_fn)(SSL_CTX *ctx, uint32_t max_early_data);
typedef int (*tyq_gen_ticket_fn)(SSL *ssl, void *arg);
typedef int (*tyq_decrypt_ticket_fn)(SSL *ssl, SSL_SESSION *session,
                                     const unsigned char *keyname,
                                     size_t keynamelen, int status, void *arg);
typedef int (*tyq_ctx_set_ticket_cb_fn)(SSL_CTX *ctx, tyq_gen_ticket_fn gen_cb,
                                        tyq_decrypt_ticket_fn dec_cb, void *arg);
typedef SSL_SESSION *(*tyq_ssl_get0_session_fn)(SSL *ssl);
typedef int (*tyq_session_set1_appdata_fn)(SSL_SESSION *session, const void *data,
                                           size_t len);
typedef int (*tyq_session_get0_appdata_fn)(SSL_SESSION *session, void **data,
                                           size_t *len);
typedef uint64_t (*tyq_ctx_set_options_fn)(SSL_CTX *ctx, uint64_t options);

static tyq_settings_default_fn q_settings_default;
static tyq_tp_default_fn q_tp_default;
static tyq_conn_client_new_fn q_client_new;
static tyq_conn_server_new_fn q_server_new;
static tyq_conn_del_fn q_conn_del;
static tyq_read_pkt_fn q_read_pkt;
static tyq_write_stream_fn q_write_stream;
static tyq_write_close_fn q_write_close;
static tyq_open_stream_fn q_open_bidi;
static tyq_open_stream_fn q_open_uni;
static tyq_shutdown_stream_fn q_shutdown_stream;
static tyq_shutdown_stream_fn q_shutdown_stream_write;
static tyq_set_native_fn q_set_native;
static tyq_set_stream_ud_fn q_set_stream_ud;
static tyq_get_bool_fn q_handshake_completed;
static tyq_get_expiry_fn q_get_expiry;
static tyq_handle_expiry_fn q_handle_expiry;
static tyq_extend_stream_offset_fn q_extend_stream_offset;
static tyq_extend_offset_fn q_extend_offset;
static tyq_extend_streams_conn_fn q_extend_streams_bidi;
static tyq_extend_streams_conn_fn q_extend_streams_uni;
static tyq_accept_fn q_accept;
static tyq_strerror_fn q_strerror;
static tyq_ccerr_default_fn q_ccerr_default;
static tyq_get_tls_alert_fn q_tls_alert;
static tyq_get_ccerr_fn q_get_ccerr;
static tyq_encode_0rtt_tp_fn q_encode_0rtt_tp;
static tyq_decode_0rtt_tp_fn q_decode_0rtt_tp;
static tyq_conn_rejected_fn q_conn_tls_early_rejected_call;
static tyq_conn_rejected_fn q_conn_get_tls_early_rejected;
static tyq_conn_version_fn q_get_client_chosen_version;
static tyq_conn_version_fn q_get_negotiated_version;
static tyq_initiate_migration_fn q_initiate_immediate_migration;

static void *q_crypto_client_initial_cb;
static void *q_crypto_recv_client_initial_cb;
static void *q_crypto_recv_crypto_cb;
static void *q_crypto_encrypt_cb;
static void *q_crypto_decrypt_cb;
static void *q_crypto_hp_mask_cb;
static void *q_crypto_recv_retry_cb;
static void *q_crypto_version_negotiation_cb;
static void *q_crypto_update_key_cb;
static void *q_crypto_delete_aead_cb;
static void *q_crypto_delete_cipher_cb;
static void *q_crypto_get_path_challenge2_cb;
static void *q_crypto_get_path_challenge_cb;
static tyq_ossl_init_fn q_ossl_init;
static tyq_ossl_ctx_new_fn q_ossl_ctx_new;
static tyq_ossl_ctx_del_fn q_ossl_ctx_del;
static tyq_ossl_ctx_set_ssl_fn q_ossl_ctx_set_ssl;
static tyq_ossl_configure_fn q_ossl_configure_client;
static tyq_ossl_configure_fn q_ossl_configure_server;
static tyq_crypto_retry_token2_fn q_retry_token2;
static tyq_crypto_write_retry_fn q_write_retry;
static tyq_crypto_reset_token_fn q_reset_token;

static tyq_method_fn q_tls_client_method;
static tyq_method_fn q_tls_server_method;
static tyq_ssl_ctx_new_fn q_ssl_ctx_new;
static tyq_ssl_ctx_free_fn q_ssl_ctx_free;
static tyq_ssl_new_fn q_ssl_new;
static tyq_ssl_free_fn q_ssl_free;
static tyq_ssl_set_app_data_fn q_ssl_set_app_data;
static tyq_ssl_ctrl_fn q_ssl_ctrl;
static tyq_ssl_ctx_ctrl_fn q_ssl_ctx_ctrl;
static tyq_ssl_set_alpn_fn q_ssl_set_alpn;
static tyq_ssl_ctx_file_fn q_ssl_use_cert_chain;
static tyq_ssl_ctx_file_fn q_ssl_use_key_file;
static tyq_ssl_ctx_check_key_fn q_ssl_check_key;
static tyq_ssl_ctx_load_verify_fn q_ssl_load_verify;
static tyq_rand_bytes_fn q_rand_bytes;
static tyq_err_get_fn q_err_get;
static tyq_err_string_fn q_err_string;
static tyq_alpn_select_fn q_alpn_select_cb; /* set by the alpn callback shim below */
static void (*q_ssl_ctx_set_alpn_select)(SSL_CTX *ctx, tyq_alpn_select_fn cb, void *arg);
static tyq_ssl_set_state_fn q_ssl_set_connect_state;
static tyq_ssl_set_state_fn q_ssl_set_accept_state;
static tyq_ssl_ctx_set_verify_fn q_ssl_ctx_set_verify;
static tyq_ssl_ctx_set_sid_fn q_ssl_ctx_set_sid_ctx;
/* Optional OpenSSL session/early-data slice: resolved with
   ty_quic_symbol_opt so a build without (say) the QUIC early-data
   entry point still loads QUIC, and only the session paths that need
   a missing symbol refuse, by name. */
static tyq_ssl_get_app_data_fn q_ssl_get_app_data;
static tyq_ssl_set_session_fn q_ssl_set_session;
static tyq_ssl_session_free_fn q_ssl_session_free;
static tyq_ssl_session_max_early_fn q_ssl_session_max_early;
static tyq_ssl_set_quic_early_fn q_ssl_set_quic_early;
static tyq_ssl_get_early_status_fn q_ssl_get_early_status;
static tyq_ctx_sess_new_fn q_ctx_sess_set_new;
static tyq_bio_new_file_fn q_bio_new_file;
static tyq_bio_free_fn q_bio_free;
static tyq_pem_write_session_fn q_pem_write_session;
static tyq_pem_read_session_fn q_pem_read_session;
static tyq_ctx_set_max_early_fn q_ctx_set_max_early;
static tyq_ctx_set_ticket_cb_fn q_ctx_set_ticket_cb;
static tyq_ssl_get0_session_fn q_ssl_get0_session;
static tyq_session_set1_appdata_fn q_session_set1_ticket_appdata;
static tyq_session_get0_appdata_fn q_session_get0_ticket_appdata;
static tyq_ctx_set_options_fn q_ctx_set_options;

#define TYQ_PROTO_VER_V1 0x00000001u
/* The callbacks version handed to the versioned constructors. V2, not V3:
   V2's boundary is the end of begin_path_validation, which is exactly the
   whole callbacks struct in ngtcp2 1.16 (Ubuntu), while 1.22 copies the same
   prefix for V2 and simply leaves its later slots (get_new_connection_id2,
   get_path_challenge_data2) empty. Both releases read the version-1 slots
   those later ones replaced, and the loader fills them, so one number serves
   both. Passing 3 is what made Ubuntu's 1.16 abort with "Unreachable". */
#define TYQ_CALLBACKS_VERSION 2
#define TYQ_SETTINGS_VERSION 3
#define TYQ_TP_VERSION 1
#define TYQ_PKT_INFO_VERSION 1
#define TYQ_ERR_RETRY (-231)
#define TYQ_ERR_DROP_CONN (-232)
#define TYQ_ERR_DRAINING (-224)
#define TYQ_ERR_CLOSING (-223)
#define TYQ_ERR_IDLE_CLOSE (-238)
#define TYQ_ERR_WRITE_MORE (-230)
#define TYQ_ERR_STREAM_NOT_FOUND (-220)
#define TYQ_ERR_STREAM_SHUT_WR (-219)
#define TYQ_ERR_STREAM_DATA_BLOCKED (-208)
#define TYQ_ERR_STREAM_ID_BLOCKED (-206)
#define TYQ_ERR_CALLBACK_FAILURE (-502)
#define TYQ_STREAM_DATA_FLAG_FIN 0x01u
#define TYQ_WRITE_STREAM_FLAG_FIN 0x02u
#define TYQ_PKT_INITIAL 0x10u
#define TYQ_TOKEN_TYPE_RETRY 1
#define TYQ_SSL_FILETYPE_PEM 1
#define TYQ_SSL_CTRL_SET_TLSEXT_HOSTNAME 55
#define TYQ_SSL_CTRL_SET_TLSEXT_HOSTNAME_LARG 0
#define TYQ_SSL_TLSEXT_ERR_OK 0
#define TYQ_SSL_VERIFY_PEER 0x01
/* OpenSSL session-cache and early-data constants (ssl.h). */
#define TYQ_SSL_CTRL_SET_SESS_CACHE_MODE 44
#define TYQ_SSL_SESS_CACHE_CLIENT 0x0001
#define TYQ_SSL_SESS_CACHE_NO_INTERNAL 0x0300
#define TYQ_SSL_EARLY_DATA_ACCEPTED 2
#define TYQ_TICKET_SUCCESS 5
#define TYQ_TICKET_SUCCESS_RENEW 6
#define TYQ_TICKET_RETURN_IGNORE 1
#define TYQ_TICKET_RETURN_IGNORE_RENEW 2
#define TYQ_TICKET_RETURN_USE 3
#define TYQ_TICKET_RETURN_USE_RENEW 4
/* SSL_OP_NO_ANTI_REPLAY (ssl.h SSL_OP_BIT(24)). */
#define TYQ_SSL_OP_NO_ANTI_REPLAY 0x01000000u

/* Early-data status bits, shared with lib/74_http3.teyru. */
enum {
  TYQ_EARLY_ATTEMPTED = 1,
  TYQ_EARLY_ACCEPTED = 2,
  TYQ_EARLY_REJECTED = 4,
  TYQ_EARLY_TICKET = 8
};

/* Pump result bits, shared with lib/74_http3.teyru. */
enum {
  TYQ_EV_PACKET = 1,
  TYQ_EV_STREAM = 2,
  TYQ_EV_HANDSHAKE = 4,
  TYQ_EV_PEER_STREAM = 8
};

/* Stream state bits, shared with lib/74_http3.teyru. */
enum { TYQ_ST_DATA = 1, TYQ_ST_FIN = 2, TYQ_ST_RESET = 4 };

static char ty_quic_global_err[512];
static int ty_quic_load_tried;
static int ty_quic_loaded;
/* One lock for the lazy library load (the tried/loaded flags and the
   global error text they publish together) and for the connection
   registry below: a second thread must never see tried-but-not-loaded,
   nor read the registry array while it is being reallocated. */
static typlat_mutex ty_quic_lock = TYPLAT_MUTEX_INITIALIZER;

/* ---- registries ---------------------------------------------------------- */

typedef struct tyq_stream tyq_stream;
typedef struct tyq_conn tyq_conn;

struct tyq_stream {
  int64_t id;
  uint8_t *in;
  size_t in_len;
  size_t in_pos;
  int fin;
  int reset;
  uint64_t reset_code;
  int closed_by_peer;
  uint8_t *out;
  size_t out_len;
  size_t out_pos;
  int want_fin;
  int fin_sent;
  int shut_wr;
};

struct tyq_conn {
  ngtcp2_conn *conn;
  SSL_CTX *ssl_ctx;
  SSL *ssl;
  ngtcp2_crypto_ossl_ctx *ossl_ctx;
  tyq_crypto_conn_ref conn_ref;
  char *cert_file;
  char *key_file;
  int is_server;
  int fd;
  struct sockaddr_storage local;
  socklen_t local_len;
  struct sockaddr_storage remote;
  socklen_t remote_len;
  int conn_created;
  int handshake_seen;
  int tx_key_seen;
  volatile int shutdown_flag;
  int closed;
  int failed;
  char err[512];
  tyq_stream **streams;
  size_t nstreams;
  int64_t *peer_queue;
  size_t peer_head;
  size_t peer_len;
  size_t peer_cap;
  uint32_t events;
  uint8_t *saved_token;
  size_t saved_tokenlen;
  tyq_cid saved_odcid;
  int saved_odcid_present;
  char *session_file;
  char *tp_file;
  int session_loaded;
  int early_possible;
  int early_attempted;
  int early_accepted;
  int early_rejected_flag;
  int ticket_seen;
  int tp_written;
  int served_once;
  tyq_cid peer_scid;
  int peer_scid_present;
  int generation;
};

static tyq_conn **ty_quic_conns;
static int64_t ty_quic_nconn;

static void ty_quic_set_err(char *dst, const char *msg) {
  snprintf(dst, 512, "%s", msg && *msg ? msg : "quic error");
}

static tyq_conn *ty_quic_conn_of_unlocked(int64_t id);

/* A registry read: takes the lock so it cannot race the array
   reallocation in ty_quic_conn_new_entry. */
static tyq_conn *ty_quic_conn_of(int64_t id) {
  typlat_mutex_lock(&ty_quic_lock);
  tyq_conn *c = ty_quic_conn_of_unlocked(id);
  typlat_mutex_unlock(&ty_quic_lock);
  return c;
}

static tyq_conn *ty_quic_conn_of_unlocked(int64_t id) {
  if (id <= 0 || id > ty_quic_nconn) return NULL;
  return ty_quic_conns[id - 1];
}

static int ty_quic_usable_conn(int64_t id, tyq_conn **out) {
  *out = NULL;
  tyq_conn *c = ty_quic_conn_of(id);
  if (!c) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
             "invalid QUIC connection handle: %lld", (long long)id);
    return -1;
  }
  if (c->closed) {
    ty_quic_set_err(c->err, "QUIC connection is closed");
    return -1;
  }
  *out = c;
  return 0;
}

static tyq_stream *ty_quic_stream_of(tyq_conn *c, int64_t stream_id) {
  for (size_t i = 0; i < c->nstreams; i++) {
    if (c->streams[i]->id == stream_id) return c->streams[i];
  }
  return NULL;
}

static tyq_stream *ty_quic_stream_new(tyq_conn *c, int64_t stream_id) {
  tyq_stream *s = (tyq_stream *)calloc(1, sizeof *s);
  if (!s) return NULL;
  s->id = stream_id;
  tyq_stream **ns =
      (tyq_stream **)realloc(c->streams, (c->nstreams + 1) * sizeof *ns);
  if (!ns) {
    free(s);
    return NULL;
  }
  c->streams = ns;
  c->streams[c->nstreams++] = s;
  return s;
}

static tyq_stream *ty_quic_stream_find_or_new(tyq_conn *c, int64_t stream_id) {
  tyq_stream *s = ty_quic_stream_of(c, stream_id);
  if (s) return s;
  return ty_quic_stream_new(c, stream_id);
}

/* Buffered stream bytes are capped at the connection flow-control
   window this layer advertises (initial_max_data, 64 MiB; see
   ty_quic_fill_params). Beyond it the append fails loudly (-2)
   instead of growing without bound while the reader lags; -1 is
   out of memory. The consumers compact consumed bytes out after
   each read and each send, so the length passed in is always the
   unconsumed count; the wrapper below passes a zero prefix. */
#define TYQ_MAX_BUFFERED (64u * 1024 * 1024)

static int ty_quic_buf_append_pos(uint8_t **buf, size_t *len, size_t pos,
                              const uint8_t *data, size_t n) {
  if (n == 0) return 0;
  size_t used = *len > pos ? *len - pos : 0;
  if (used >= TYQ_MAX_BUFFERED || n > (size_t)TYQ_MAX_BUFFERED - used) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
             "QUIC stream buffer limit exceeded");
    return -2;
  }
  if (n > (size_t)-1 - *len) return -1;
  uint8_t *nb = (uint8_t *)realloc(*buf, *len + n);
  if (!nb) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err, "out of memory");
    return -1;
  }
  memcpy(nb + *len, data, n);
  *buf = nb;
  *len += n;
  return 0;
}

/* The append every caller uses: with the compaction above, the
   unconsumed count is the buffer length, so the prefix is zero. */
static int ty_quic_buf_append(uint8_t **buf, size_t *len, const uint8_t *data,
                              size_t n) {
  return ty_quic_buf_append_pos(buf, len, 0, data, n);
}

static void ty_quic_note_peer_stream(tyq_conn *c, int64_t stream_id) {
  if (c->peer_len >= c->peer_cap) {
    size_t cap = c->peer_cap ? c->peer_cap * 2 : 16;
    int64_t *nq = (int64_t *)realloc(c->peer_queue, cap * sizeof *nq);
    if (!nq) return;
    c->peer_queue = nq;
    c->peer_cap = cap;
  }
  c->peer_queue[c->peer_len++] = stream_id;
  c->events |= TYQ_EV_PEER_STREAM;
}

/* ---- loading ------------------------------------------------------------- */

#if !defined(_WIN32)
static int ty_quic_symbol(void *handle, const char *name, void **slot) {
  void *p = dlsym(handle, name);
  if (!p) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
             "QUIC library not found: a needed library has no %s", name);
    return -1;
  }
  *slot = p;
  return 0;
}

/* A symbol some ngtcp2 releases have and older ones do not. The version-1
   callback it replaces lives in the same soname, so both resolve into fields
   that exist in every release, and a caller sets whichever it found. */
static int ty_quic_symbol_opt(void *handle, const char *name, void **slot) {
  void *p = dlsym(handle, name);
  *slot = p;
  return p ? 0 : -1;
}
#endif

static int ty_quic_alpn_select(SSL *ssl, unsigned char **out, unsigned char *outlen,
                               const unsigned char *in, unsigned int inlen,
                               void *arg) {
  /* The upstream examples' shape: walk the client's protocol list by
     its length prefixes and take "h3" when it is offered. */
  unsigned int i = 0;
  (void)ssl;
  (void)arg;
  while (i < inlen) {
    unsigned int plen = in[i];
    if (plen == 2 && i + 1 + plen <= inlen && in[i + 1] == 'h' && in[i + 2] == '3') {
      *out = (unsigned char *)(in + i + 1);
      *outlen = (unsigned char)plen;
      return TYQ_SSL_TLSEXT_ERR_OK;
    }
    i += 1 + plen;
  }
  return 2; /* SSL_TLSEXT_ERR_ALERT_FATAL */
}
/* Runs under ty_quic_lock (see the wrapper below): the tried flag,
   the loaded flag, and the global error text are published together,
   so a second thread never sees tried-but-not-loaded. */
static int ty_quic_load_locked(void) {
  if (ty_quic_loaded) return 0;
  if (ty_quic_load_tried) return -1;
  ty_quic_load_tried = 1;
#if defined(_WIN32)
  snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
           "QUIC library not found: QUIC support is POSIX-only in this build "
           "(no dlopen of libngtcp2)");
  return -1;
#else
  void *h = dlopen("libngtcp2.so.16", RTLD_NOW | RTLD_LOCAL);
  const char *detail = h ? NULL : dlerror();
  if (!h) {
    h = dlopen("libngtcp2.so", RTLD_NOW | RTLD_LOCAL);
    if (!h) detail = dlerror();
  }
  if (!h) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
             "QUIC library not found: libngtcp2.so.16 (%s)",
             detail && *detail ? detail : "load failed");
    return -1;
  }
  void *hc = dlopen("libngtcp2_crypto_ossl.so.0", RTLD_NOW | RTLD_LOCAL);
  if (!hc) hc = dlopen("libngtcp2_crypto_ossl.so", RTLD_NOW | RTLD_LOCAL);
  if (!hc) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
             "QUIC library not found: libngtcp2_crypto_ossl.so.0 (%s)",
             dlerror() ? dlerror() : "load failed");
    return -1;
  }
  void *hs = dlopen("libssl.so.3", RTLD_NOW | RTLD_LOCAL);
  if (!hs) hs = dlopen("libssl.so", RTLD_NOW | RTLD_LOCAL);
  if (!hs) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
             "QUIC library not found: libssl.so.3 (%s)",
             dlerror() ? dlerror() : "load failed");
    return -1;
  }
  void *hk = dlopen("libcrypto.so.3", RTLD_NOW | RTLD_LOCAL);
  if (!hk) hk = dlopen("libcrypto.so", RTLD_NOW | RTLD_LOCAL);
  if (!hk) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
             "QUIC library not found: libcrypto.so.3 (%s)",
             dlerror() ? dlerror() : "load failed");
    return -1;
  }
  q_alpn_select_cb = ty_quic_alpn_select;
  if (ty_quic_symbol(h, "ngtcp2_settings_default_versioned",
                     (void **)&q_settings_default) < 0 ||
      ty_quic_symbol(h, "ngtcp2_transport_params_default_versioned",
                     (void **)&q_tp_default) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_client_new_versioned", (void **)&q_client_new) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_server_new_versioned", (void **)&q_server_new) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_del", (void **)&q_conn_del) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_read_pkt_versioned", (void **)&q_read_pkt) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_writev_stream_versioned",
                     (void **)&q_write_stream) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_write_connection_close_versioned",
                     (void **)&q_write_close) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_open_bidi_stream", (void **)&q_open_bidi) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_open_uni_stream", (void **)&q_open_uni) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_shutdown_stream", (void **)&q_shutdown_stream) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_shutdown_stream_write",
                     (void **)&q_shutdown_stream_write) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_set_tls_native_handle",
                     (void **)&q_set_native) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_set_stream_user_data",
                     (void **)&q_set_stream_ud) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_get_handshake_completed",
                     (void **)&q_handshake_completed) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_get_expiry", (void **)&q_get_expiry) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_handle_expiry", (void **)&q_handle_expiry) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_extend_max_stream_offset",
                     (void **)&q_extend_stream_offset) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_extend_max_offset", (void **)&q_extend_offset) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_extend_max_streams_bidi",
                     (void **)&q_extend_streams_bidi) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_extend_max_streams_uni",
                     (void **)&q_extend_streams_uni) < 0 ||
      ty_quic_symbol(h, "ngtcp2_accept", (void **)&q_accept) < 0 ||
      ty_quic_symbol(h, "ngtcp2_strerror", (void **)&q_strerror) < 0 ||
      ty_quic_symbol(h, "ngtcp2_ccerr_default", (void **)&q_ccerr_default) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_get_tls_alert", (void **)&q_tls_alert) < 0 ||
      ty_quic_symbol(h, "ngtcp2_conn_get_ccerr", (void **)&q_get_ccerr) < 0 ||
      /* The 0-RTT and migration symbols are optional, like the OpenSSL
         session slice: a library old enough to lack them still serves plain
         1-RTT connections, and the paths that need them refuse by name. */
      (ty_quic_symbol_opt(h, "ngtcp2_conn_encode_0rtt_transport_params",
                          (void **)&q_encode_0rtt_tp),
       ty_quic_symbol_opt(h, "ngtcp2_conn_decode_and_set_0rtt_transport_params",
                          (void **)&q_decode_0rtt_tp),
       ty_quic_symbol_opt(h, "ngtcp2_conn_tls_early_data_rejected",
                          (void **)&q_conn_tls_early_rejected_call),
       ty_quic_symbol_opt(h, "ngtcp2_conn_get_tls_early_data_rejected",
                          (void **)&q_conn_get_tls_early_rejected),
       ty_quic_symbol_opt(h, "ngtcp2_conn_get_client_chosen_version",
                          (void **)&q_get_client_chosen_version),
       ty_quic_symbol_opt(h, "ngtcp2_conn_get_negotiated_version",
                          (void **)&q_get_negotiated_version),
       ty_quic_symbol_opt(h, "ngtcp2_conn_initiate_immediate_migration",
                          (void **)&q_initiate_immediate_migration),
       0) ||
      ty_quic_symbol(hc, "ngtcp2_crypto_client_initial_cb",
                     &q_crypto_client_initial_cb) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_recv_client_initial_cb",
                     &q_crypto_recv_client_initial_cb) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_recv_crypto_data_cb",
                     &q_crypto_recv_crypto_cb) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_encrypt_cb", &q_crypto_encrypt_cb) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_decrypt_cb", &q_crypto_decrypt_cb) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_hp_mask_cb", &q_crypto_hp_mask_cb) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_recv_retry_cb", &q_crypto_recv_retry_cb) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_version_negotiation_cb",
                     &q_crypto_version_negotiation_cb) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_update_key_cb", &q_crypto_update_key_cb) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_delete_crypto_aead_ctx_cb",
                     &q_crypto_delete_aead_cb) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_delete_crypto_cipher_ctx_cb",
                     &q_crypto_delete_cipher_cb) < 0 ||
      /* Both forms are resolved when both exist: the callbacks version this
         file hands the constructors is V2, whose prefix ends at
         begin_path_validation -- past the version-1 slot but before the
         version-2 one -- so the version-1 callback is the one a 1.22 library
         actually copies. A 1.16 library has only the version-1 symbol. */
      (ty_quic_symbol_opt(hc, "ngtcp2_crypto_get_path_challenge_data2_cb",
                          &q_crypto_get_path_challenge2_cb),
       ty_quic_symbol_opt(hc, "ngtcp2_crypto_get_path_challenge_data_cb",
                          &q_crypto_get_path_challenge_cb),
       (q_crypto_get_path_challenge2_cb || q_crypto_get_path_challenge_cb)
           ? 0
           : (snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
                       "QUIC library not found: this ngtcp2 has neither "
                       "get_path_challenge_data_cb nor its version-2 form"),
              1)) ||
      ty_quic_symbol(hc, "ngtcp2_crypto_ossl_init", (void **)&q_ossl_init) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_ossl_ctx_new", (void **)&q_ossl_ctx_new) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_ossl_ctx_del", (void **)&q_ossl_ctx_del) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_ossl_ctx_set_ssl",
                     (void **)&q_ossl_ctx_set_ssl) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_ossl_configure_client_session",
                     (void **)&q_ossl_configure_client) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_ossl_configure_server_session",
                     (void **)&q_ossl_configure_server) < 0 ||
      /* The version-1 and version-2 retry-token generators have identical
         prototypes (only the token format differs), so one slot serves both;
         an older library may have only the version-1 symbol. */
      (ty_quic_symbol_opt(hc, "ngtcp2_crypto_generate_retry_token2",
                          (void **)&q_retry_token2) < 0 &&
       ty_quic_symbol(hc, "ngtcp2_crypto_generate_retry_token",
                      (void **)&q_retry_token2) < 0) ||
      ty_quic_symbol(hc, "ngtcp2_crypto_write_retry", (void **)&q_write_retry) < 0 ||
      ty_quic_symbol(hc, "ngtcp2_crypto_generate_stateless_reset_token",
                     (void **)&q_reset_token) < 0 ||
      ty_quic_symbol(hs, "TLS_client_method", (void **)&q_tls_client_method) < 0 ||
      ty_quic_symbol(hs, "TLS_server_method", (void **)&q_tls_server_method) < 0 ||
      ty_quic_symbol(hs, "SSL_CTX_new", (void **)&q_ssl_ctx_new) < 0 ||
      ty_quic_symbol(hs, "SSL_CTX_free", (void **)&q_ssl_ctx_free) < 0 ||
      ty_quic_symbol(hs, "SSL_new", (void **)&q_ssl_new) < 0 ||
      ty_quic_symbol(hs, "SSL_free", (void **)&q_ssl_free) < 0 ||
      ty_quic_symbol(hs, "SSL_set_ex_data", (void **)&q_ssl_set_app_data) < 0 ||
      ty_quic_symbol(hs, "SSL_ctrl", (void **)&q_ssl_ctrl) < 0 ||
      ty_quic_symbol(hs, "SSL_CTX_ctrl", (void **)&q_ssl_ctx_ctrl) < 0 ||
      ty_quic_symbol(hs, "SSL_set_alpn_protos", (void **)&q_ssl_set_alpn) < 0 ||
      ty_quic_symbol(hs, "SSL_CTX_use_certificate_chain_file",
                     (void **)&q_ssl_use_cert_chain) < 0 ||
      ty_quic_symbol(hs, "SSL_CTX_use_PrivateKey_file", (void **)&q_ssl_use_key_file) < 0 ||
      ty_quic_symbol(hs, "SSL_CTX_check_private_key", (void **)&q_ssl_check_key) < 0 ||
      ty_quic_symbol(hs, "SSL_CTX_load_verify_locations",
                     (void **)&q_ssl_load_verify) < 0 ||
      ty_quic_symbol(hs, "SSL_CTX_set_alpn_select_cb",
                     (void **)&q_ssl_ctx_set_alpn_select) < 0 ||
      ty_quic_symbol(hs, "SSL_set_connect_state", (void **)&q_ssl_set_connect_state) < 0 ||
      ty_quic_symbol(hs, "SSL_set_accept_state", (void **)&q_ssl_set_accept_state) < 0 ||
      ty_quic_symbol(hs, "SSL_CTX_set_verify", (void **)&q_ssl_ctx_set_verify) < 0 ||
      ty_quic_symbol(hs, "SSL_CTX_set_session_id_context", (void **)&q_ssl_ctx_set_sid_ctx) < 0 ||
      ty_quic_symbol(hk, "RAND_bytes", (void **)&q_rand_bytes) < 0 ||
      ty_quic_symbol(hk, "ERR_get_error", (void **)&q_err_get) < 0 ||
      ty_quic_symbol(hk, "ERR_reason_error_string", (void **)&q_err_string) < 0) {
    return -1;
  }
  /* The session/0-RTT OpenSSL slice is optional at load (see the
     declarations): a missing entry point disables only the paths
     that need it, which check and refuse by name. */
  ty_quic_symbol_opt(hs, "SSL_get_ex_data", (void **)&q_ssl_get_app_data);
  ty_quic_symbol_opt(hs, "SSL_set_session", (void **)&q_ssl_set_session);
  ty_quic_symbol_opt(hs, "SSL_SESSION_free", (void **)&q_ssl_session_free);
  ty_quic_symbol_opt(hs, "SSL_SESSION_get_max_early_data",
                     (void **)&q_ssl_session_max_early);
  ty_quic_symbol_opt(hs, "SSL_set_quic_tls_early_data_enabled",
                     (void **)&q_ssl_set_quic_early);
  ty_quic_symbol_opt(hs, "SSL_get_early_data_status",
                     (void **)&q_ssl_get_early_status);
  ty_quic_symbol_opt(hs, "SSL_CTX_sess_set_new_cb", (void **)&q_ctx_sess_set_new);
  ty_quic_symbol_opt(hk, "BIO_new_file", (void **)&q_bio_new_file);
  ty_quic_symbol_opt(hk, "BIO_free", (void **)&q_bio_free);
  ty_quic_symbol_opt(hs, "PEM_write_bio_SSL_SESSION",
                     (void **)&q_pem_write_session);
  ty_quic_symbol_opt(hs, "PEM_read_bio_SSL_SESSION", (void **)&q_pem_read_session);
  ty_quic_symbol_opt(hs, "SSL_CTX_set_max_early_data",
                     (void **)&q_ctx_set_max_early);
  ty_quic_symbol_opt(hs, "SSL_CTX_set_session_ticket_cb",
                     (void **)&q_ctx_set_ticket_cb);
  /* SSL_get0_session is a macro for SSL_get_session in ssl.h. */
  ty_quic_symbol_opt(hs, "SSL_get_session", (void **)&q_ssl_get0_session);
  ty_quic_symbol_opt(hs, "SSL_SESSION_set1_ticket_appdata",
                     (void **)&q_session_set1_ticket_appdata);
  ty_quic_symbol_opt(hs, "SSL_SESSION_get0_ticket_appdata",
                     (void **)&q_session_get0_ticket_appdata);
  ty_quic_symbol_opt(hs, "SSL_CTX_set_options", (void **)&q_ctx_set_options);
  if (q_ossl_init() != 0) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
             "QUIC library not found: ngtcp2_crypto_ossl_init failed");
    return -1;
  }
  ty_quic_loaded = 1;
  return 0;
#endif
}

static int ty_quic_load(void) {
  typlat_mutex_lock(&ty_quic_lock);
  int rv = ty_quic_load_locked();
  typlat_mutex_unlock(&ty_quic_lock);
  return rv;
}

/* The bytes of a Teyru string as a C string, or NULL (same rule as
   tyrt_sqlite.c: a NUL inside would name something else if truncated). */
static const char *ty_quic_cstr(tystr *s) {
  if (!s) return NULL;
  if ((int64_t)strlen(TY_STR_DATA(s)) != s->blen) return NULL;
  return TY_STR_DATA(s);
}

static int ty_quic_out_id(tyarr *out, int64_t id) {
  if (!out || out->esize != 8 || out->len < 1) return -1;
  ((int64_t *)out->data)[0] = id;
  return 0;
}

static tyq_tstamp ty_quic_now(void) {
  struct timespec tp;
  if (clock_gettime(CLOCK_MONOTONIC, &tp) != 0) return 0;
  return (tyq_tstamp)tp.tv_sec * 1000000000ULL + (tyq_tstamp)tp.tv_nsec;
}

static tyq_tstamp ty_quic_now_ms(void) { return ty_quic_now() / 1000000ULL; }

static void ty_quic_ssl_err(tyq_conn *c, const char *what) {
  unsigned long e = q_err_get ? q_err_get() : 0;
  const char *s = e && q_err_string ? q_err_string(e) : NULL;
  snprintf(c->err, sizeof c->err, "%s: %s", what, s && *s ? s : "OpenSSL error");
}

static ngtcp2_conn *ty_quic_get_conn(tyq_crypto_conn_ref *ref) {
  tyq_conn *c = (tyq_conn *)ref->user_data;
  return c ? c->conn : NULL;
}

/* ---- ngtcp2 callbacks --------------------------------------------------- */

static void ty_quic_rand_cb(uint8_t *dest, size_t destlen, const tyq_rand_ctx *ctx) {
  (void)ctx;
  if (!q_rand_bytes || q_rand_bytes(dest, (int)destlen) != 1) {
    /* No error channel here: a failed RAND_bytes must not silently
       hand ngtcp2 zero bytes, so abort is the examples' answer. */
    abort();
  }
}

static int ty_quic_get_new_cid2(ngtcp2_conn *conn, tyq_cid *cid,
                                tyq_stateless_reset_token *token, size_t cidlen,
                                void *user_data) {
  (void)conn;
  (void)user_data;
  if (cidlen > sizeof cid->data) cidlen = sizeof cid->data;
  if (q_rand_bytes(cid->data, (int)cidlen) != 1 ||
      q_rand_bytes(token->data, (int)sizeof token->data) != 1) {
    return TYQ_ERR_CALLBACK_FAILURE;
  }
  cid->datalen = cidlen;
  return 0;
}

static int ty_quic_handshake_completed_cb(ngtcp2_conn *conn, void *user_data) {
  tyq_conn *c = (tyq_conn *)user_data;
  (void)conn;
  if (c) {
    c->handshake_seen = 1;
    c->events |= TYQ_EV_HANDSHAKE;
    if (!c->is_server && c->session_file) {
      /* Persist the transport parameters a later connection needs to
         offer 0-RTT (the upstream client's handshake_completed). */
      if (!c->tp_written && q_encode_0rtt_tp && c->tp_file) {
        uint8_t buf[512];
        tyq_ssize n = q_encode_0rtt_tp(conn, buf, sizeof buf);
        if (n > 0) {
          FILE *f = fopen(c->tp_file, "wb");
          if (f) {
            if (fwrite(buf, 1, (size_t)n, f) == (size_t)n) c->tp_written = 1;
            fclose(f);
          }
        }
      }
      /* OpenSSL reports early-data acceptance only now (after the
         handshake), so ask it and, on rejection, tell ngtcp2 to
         discard the early streams -- the upstream ossl shape. */
      if (c->early_attempted && !c->early_accepted &&
          !c->early_rejected_flag && q_ssl_get_early_status && c->ssl) {
        if (q_ssl_get_early_status(c->ssl) == TYQ_SSL_EARLY_DATA_ACCEPTED) {
          c->early_accepted = 1;
        } else {
          if (q_conn_tls_early_rejected_call) q_conn_tls_early_rejected_call(conn);
        }
      }
    }
  }
  return 0;
}

static int ty_quic_early_rejected_cb(ngtcp2_conn *conn, void *user_data) {
  tyq_conn *c = (tyq_conn *)user_data;
  (void)conn;
  if (c) {
    c->early_rejected_flag = 1;
    c->events |= TYQ_EV_HANDSHAKE;
  }
  return 0;
}

/* SSL_CTX_sess_set_new_cb: persist each new session ticket as PEM,
   overwriting any previous one (the upstream ossl client's shape).
   The SSL object's app data is this file's conn_ref, whose user_data
   is the registry entry holding the session file path. */
static int ty_quic_new_session_cb(SSL *ssl, SSL_SESSION *session) {
  if (!q_ssl_get_app_data || !q_bio_new_file || !q_bio_free ||
      !q_pem_write_session) {
    return 0;
  }
  tyq_crypto_conn_ref *ref =
      (tyq_crypto_conn_ref *)q_ssl_get_app_data(ssl, 0);
  tyq_conn *c = ref ? (tyq_conn *)ref->user_data : NULL;
  if (!c || !c->session_file) return 0;
  BIO *bio = q_bio_new_file(c->session_file, "w");
  if (!bio) return 0;
  if (q_pem_write_session(bio, session) == 1) c->ticket_seen = 1;
  q_bio_free(bio);
  return 0;
}

/* Server session-ticket callbacks (the upstream ossl server's shape):
   generation pins the negotiated QUIC version in the ticket appdata;
   decryption uses the ticket only when that version is the one this
   connection's client chose. */
static int ty_quic_gen_ticket_cb(SSL *ssl, void *arg) {
  (void)arg;
  if (!q_ssl_get_app_data || !q_ssl_get0_session ||
      !q_session_set1_ticket_appdata || !q_get_negotiated_version) {
    return 0;
  }
  tyq_crypto_conn_ref *ref =
      (tyq_crypto_conn_ref *)q_ssl_get_app_data(ssl, 0);
  ngtcp2_conn *conn = ref ? ref->get_conn(ref) : NULL;
  if (!conn) return 0;
  uint32_t v = q_get_negotiated_version(conn);
  uint32_t ver = (v << 24) | ((v & 0xff00u) << 8) | ((v >> 8) & 0xff00u) | (v >> 24);
  SSL_SESSION *session = q_ssl_get0_session(ssl);
  if (!session) return 0;
  return q_session_set1_ticket_appdata(session, &ver, sizeof ver) ? 1 : 0;
}

static int ty_quic_decrypt_ticket_cb(SSL *ssl, SSL_SESSION *session,
                                     const unsigned char *keyname,
                                     size_t keynamelen, int status, void *arg) {
  (void)keyname;
  (void)keynamelen;
  (void)arg;
  switch (status) {
  case TYQ_TICKET_SUCCESS:
    break;
  case TYQ_TICKET_SUCCESS_RENEW:
    break;
  default:
    return TYQ_TICKET_RETURN_IGNORE_RENEW;
  }
  int renew = status == TYQ_TICKET_SUCCESS_RENEW;
  if (!q_ssl_get_app_data || !q_session_get0_ticket_appdata ||
      !q_get_client_chosen_version) {
    return renew ? TYQ_TICKET_RETURN_IGNORE_RENEW : TYQ_TICKET_RETURN_IGNORE;
  }
  void *pver = NULL;
  size_t verlen = 0;
  if (!q_session_get0_ticket_appdata(session, &pver, &verlen) ||
      verlen != sizeof(uint32_t) || !pver) {
    return renew ? TYQ_TICKET_RETURN_IGNORE_RENEW : TYQ_TICKET_RETURN_IGNORE;
  }
  uint32_t ver;
  memcpy(&ver, pver, sizeof ver);
  ver = (ver << 24) | ((ver & 0xff00u) << 8) | ((ver >> 8) & 0xff00u) | (ver >> 24);
  tyq_crypto_conn_ref *ref =
      (tyq_crypto_conn_ref *)q_ssl_get_app_data(ssl, 0);
  ngtcp2_conn *conn = ref ? ref->get_conn(ref) : NULL;
  if (!conn || q_get_client_chosen_version(conn) != ver) {
    return renew ? TYQ_TICKET_RETURN_IGNORE_RENEW : TYQ_TICKET_RETURN_IGNORE;
  }
  return renew ? TYQ_TICKET_RETURN_USE_RENEW : TYQ_TICKET_RETURN_USE;
}

static int ty_quic_handshake_confirmed_cb(ngtcp2_conn *conn, void *user_data) {
  return ty_quic_handshake_completed_cb(conn, user_data);
}

static int ty_quic_recv_key_cb(ngtcp2_conn *conn, tyq_encryption_level level,
                               void *user_data) {
  tyq_conn *c = (tyq_conn *)user_data;
  (void)conn;
  if (c && level == TYQ_ENC_1RTT) {
    c->tx_key_seen = 1;
    c->events |= TYQ_EV_HANDSHAKE;
  }
  return 0;
}

static int ty_quic_recv_stream_data_cb(ngtcp2_conn *conn, uint32_t flags,
                                       int64_t stream_id, uint64_t offset,
                                       const uint8_t *data, size_t datalen,
                                       void *user_data, void *stream_user_data) {
  tyq_conn *c = (tyq_conn *)user_data;
  tyq_stream *s = (tyq_stream *)stream_user_data;
  (void)offset;
  if (!c) return TYQ_ERR_CALLBACK_FAILURE;
  if (!s) s = ty_quic_stream_find_or_new(c, stream_id);
  if (!s) return TYQ_ERR_CALLBACK_FAILURE;
  if (datalen > 0 && ty_quic_buf_append(&s->in, &s->in_len, data, datalen) < 0) {
    return TYQ_ERR_CALLBACK_FAILURE;
  }
  if (flags & TYQ_STREAM_DATA_FLAG_FIN) s->fin = 1;
  c->events |= TYQ_EV_STREAM;
  if (datalen > 0) {
    q_extend_stream_offset(conn, stream_id, datalen);
    q_extend_offset(conn, datalen);
  }
  return 0;
}

static int ty_quic_stream_open_cb(ngtcp2_conn *conn, int64_t stream_id,
                                  void *user_data) {
  tyq_conn *c = (tyq_conn *)user_data;
  if (!c) return TYQ_ERR_CALLBACK_FAILURE;
  tyq_stream *s = ty_quic_stream_find_or_new(c, stream_id);
  if (!s) return TYQ_ERR_CALLBACK_FAILURE;
  q_set_stream_ud(conn, stream_id, s);
  ty_quic_note_peer_stream(c, stream_id);
  return 0;
}

static int ty_quic_stream_close_cb(ngtcp2_conn *conn, uint32_t flags,
                                   int64_t stream_id, uint64_t app_error_code,
                                   void *user_data, void *stream_user_data) {
  tyq_conn *c = (tyq_conn *)user_data;
  tyq_stream *s = (tyq_stream *)stream_user_data;
  (void)conn;
  (void)flags;
  (void)app_error_code;
  if (!c || !s) {
    if (c) s = ty_quic_stream_of(c, stream_id);
    if (!s) return 0;
  }
  s->closed_by_peer = 1;
  c->events |= TYQ_EV_STREAM;
  return 0;
}

static int ty_quic_stream_reset_cb(ngtcp2_conn *conn, int64_t stream_id,
                                   uint64_t final_size, uint64_t app_error_code,
                                   void *user_data, void *stream_user_data) {
  tyq_conn *c = (tyq_conn *)user_data;
  tyq_stream *s = (tyq_stream *)stream_user_data;
  (void)conn;
  (void)final_size;
  if (!c) return TYQ_ERR_CALLBACK_FAILURE;
  if (!s) s = ty_quic_stream_find_or_new(c, stream_id);
  if (!s) return TYQ_ERR_CALLBACK_FAILURE;
  s->reset = 1;
  s->reset_code = app_error_code;
  c->events |= TYQ_EV_STREAM;
  return 0;
}

static int ty_quic_stop_sending_cb(ngtcp2_conn *conn, int64_t stream_id,
                                   uint64_t app_error_code, void *user_data,
                                   void *stream_user_data) {
  tyq_conn *c = (tyq_conn *)user_data;
  tyq_stream *s = (tyq_stream *)stream_user_data;
  (void)conn;
  if (!c) return 0;
  if (!s) s = ty_quic_stream_find_or_new(c, stream_id);
  if (s) {
    s->reset = 1;
    s->reset_code = app_error_code;
    c->events |= TYQ_EV_STREAM;
  }
  return 0;
}

static int ty_quic_extend_stream_data_cb(ngtcp2_conn *conn, int64_t stream_id,
                                         uint64_t max_data, void *user_data,
                                         void *stream_user_data) {
  (void)max_data;
  (void)user_data;
  (void)stream_user_data;
  q_extend_stream_offset(conn, stream_id, 1048576);
  q_extend_offset(conn, 1048576);
  return 0;
}

static int ty_quic_extend_remote_bidi_cb(ngtcp2_conn *conn, uint64_t max_streams,
                                         void *user_data) {
  (void)max_streams;
  (void)user_data;
  q_extend_streams_bidi(conn, 100);
  return 0;
}

static int ty_quic_extend_local_cb(ngtcp2_conn *conn, uint64_t max_streams,
                                   void *user_data) {
  (void)conn;
  (void)max_streams;
  (void)user_data;
  return 0;
}

static void ty_quic_fill_callbacks(tyq_conn *c, tyq_callbacks *cb) {
  memset(cb, 0, sizeof *cb);
  if (c->is_server) {
    cb->recv_client_initial = (tyq_recv_client_initial_fn)q_crypto_recv_client_initial_cb;
  } else {
    cb->client_initial = (tyq_simple_cb)q_crypto_client_initial_cb;
    cb->recv_retry = (tyq_recv_retry_fn)q_crypto_recv_retry_cb;
  }
  cb->recv_crypto_data = (tyq_recv_crypto_data_fn)q_crypto_recv_crypto_cb;
  cb->handshake_completed = ty_quic_handshake_completed_cb;
  cb->handshake_confirmed = ty_quic_handshake_confirmed_cb;
  cb->encrypt = (tyq_encrypt_fn)q_crypto_encrypt_cb;
  cb->decrypt = (tyq_decrypt_fn)q_crypto_decrypt_cb;
  cb->hp_mask = (tyq_hp_mask_fn)q_crypto_hp_mask_cb;
  cb->recv_stream_data = ty_quic_recv_stream_data_cb;
  cb->stream_open = ty_quic_stream_open_cb;
  cb->stream_close = ty_quic_stream_close_cb;
  cb->stream_reset = ty_quic_stream_reset_cb;
  cb->rand = ty_quic_rand_cb;
  cb->update_key = (tyq_update_key_fn)q_crypto_update_key_cb;
  cb->extend_max_stream_data = ty_quic_extend_stream_data_cb;
  cb->extend_max_remote_streams_bidi = ty_quic_extend_remote_bidi_cb;
  cb->extend_max_local_streams_bidi = ty_quic_extend_local_cb;
  cb->extend_max_local_streams_uni = ty_quic_extend_local_cb;
  cb->delete_crypto_aead_ctx = (tyq_delete_ctx_fn)q_crypto_delete_aead_cb;
  cb->delete_crypto_cipher_ctx = (tyq_delete_ctx_fn)q_crypto_delete_cipher_cb;
  cb->stream_stop_sending = ty_quic_stop_sending_cb;
  cb->version_negotiation = (tyq_version_negotiation_fn)q_crypto_version_negotiation_cb;
  cb->recv_rx_key = ty_quic_recv_key_cb;
  cb->recv_tx_key = ty_quic_recv_key_cb;
  cb->tls_early_data_rejected = ty_quic_early_rejected_cb;
  cb->get_new_connection_id2 = ty_quic_get_new_cid2;
  /* The same function answers the version-1 slot: its third argument is the
     same 16-byte token as a pointer instead of a struct pointer. */
  cb->get_new_connection_id = (tyq_any_fn)ty_quic_get_new_cid2;
  cb->get_path_challenge_data2 = (tyq_get_path_challenge2_fn)q_crypto_get_path_challenge2_cb;
  /* The version-1 callback is what releases before 1.17 read; the version-2
     one is what later releases prefer. Setting both is what makes one
     binding serve Ubuntu's 1.16 and a 1.22 build alike. */
  cb->get_path_challenge_data = (tyq_any_fn)q_crypto_get_path_challenge_cb;
}

static void ty_quic_fill_params(tyq_conn *c, tyq_transport_params *params) {
  q_tp_default(TYQ_TP_VERSION, params);
  params->initial_max_stream_data_bidi_local = 16777216;
  params->initial_max_stream_data_bidi_remote = 16777216;
  params->initial_max_stream_data_uni = 16777216;
  params->initial_max_data = 67108864;
  params->initial_max_streams_bidi = 100;
  params->initial_max_streams_uni = 100;
  /* max_idle_timeout keeps ngtcp2's default: the field is a duration
     in nanosecond ticks, so a millisecond-looking constant would be
     a microsecond-scale idle timer. */
  params->active_connection_id_limit = 7;
  params->grease_quic_bit = 1;
  if (c->is_server) {
    static const uint8_t secret[] = "teyru-quic-stateless-reset-secret";
    tyq_cid scid;
    memset(&scid, 0, sizeof scid);
    scid.datalen = c->local_len > 0 ? 18 : 18;
    if (q_rand_bytes(scid.data, (int)scid.datalen) == 1 &&
        q_reset_token(params->stateless_reset_token, secret, sizeof secret - 1,
                      &scid) == 0) {
      params->stateless_reset_token_present = 1;
    }
  }
}

static tyq_path ty_quic_path_of(tyq_conn *c) {
  tyq_path p;
  memset(&p, 0, sizeof p);
  p.local.addr = (struct sockaddr *)&c->local;
  p.local.addrlen = c->local_len;
  p.remote.addr = (struct sockaddr *)&c->remote;
  p.remote.addrlen = c->remote_len;
  p.user_data = c;
  return p;
}

/* One SSL object for this connection, configured for QUIC. The
   ngtcp2_crypto_conn_ref is handed to OpenSSL as its app data so the
   crypto callbacks can find the ngtcp2_conn (the upstream ossl examples'
   shape); the ref points back at this registry entry, which outlives
   the SSL object by construction (see ty_quic_free_conn). */
static int ty_quic_setup_ssl_impl(tyq_conn *c, const char *sni, const char *trust) {
  c->conn_ref.get_conn = ty_quic_get_conn;
  c->conn_ref.user_data = c;
    if (q_ossl_ctx_new(&c->ossl_ctx, NULL) != 0) {
    ty_quic_set_err(c->err, "ngtcp2_crypto_ossl_ctx_new failed");
    return -1;
  }
  /* A server entry keeps one SSL_CTX for every connection it serves,
     so its session-ticket keys survive into the next connection and
     a ticket issued by the first can be redeemed by the second. */
  int fresh_ctx = c->ssl_ctx == NULL;
  if (fresh_ctx) {
    c->ssl_ctx = q_ssl_ctx_new(c->is_server ? q_tls_server_method()
                                          : q_tls_client_method());
  }
      if (!c->ssl_ctx) {
    ty_quic_ssl_err(c, "SSL_CTX_new");
    return -1;
  }
  if (c->is_server) {
    if (fresh_ctx) {
    static const unsigned char sid_ctx[] = "teyru quic server";
    q_ssl_ctx_set_sid_ctx(c->ssl_ctx, sid_ctx, (int)(sizeof sid_ctx - 1));
    q_ssl_ctx_set_alpn_select(c->ssl_ctx, q_alpn_select_cb, NULL);
    if (q_ssl_use_cert_chain(c->ssl_ctx, c->cert_file, TYQ_SSL_FILETYPE_PEM) != 1) {
      ty_quic_ssl_err(c, "cannot load server certificate");
      return -1;
    }
    if (q_ssl_use_key_file(c->ssl_ctx, c->key_file, TYQ_SSL_FILETYPE_PEM) != 1) {
      ty_quic_ssl_err(c, "cannot load server private key");
      return -1;
    }
    if (q_ssl_check_key(c->ssl_ctx) != 1) {
      ty_quic_ssl_err(c, "server certificate and key do not match");
      return -1;
    }
    if (q_ctx_set_max_early) q_ctx_set_max_early(c->ssl_ctx, UINT32_MAX);
    /* With anti-replay on, OpenSSL redeems early-data tickets from
       its stateful cache and never calls the decrypt callback below;
       disabling it (the upstream ossl server's choice) takes the
       stateless ticket path this server's callbacks implement. The
       replay tradeoff is the loopback one named in the header. */
    if (q_ctx_set_options) q_ctx_set_options(c->ssl_ctx, TYQ_SSL_OP_NO_ANTI_REPLAY);
    if (q_ctx_set_ticket_cb && q_ssl_get0_session &&
        q_session_set1_ticket_appdata && q_session_get0_ticket_appdata) {
      q_ctx_set_ticket_cb(c->ssl_ctx, ty_quic_gen_ticket_cb,
                          ty_quic_decrypt_ticket_cb, NULL);
    }
    }
  } else {
    if (trust && trust[0]) {
    if (q_ssl_load_verify(c->ssl_ctx, trust, NULL) != 1) {
        ty_quic_ssl_err(c, "cannot load QUIC trust certificate");
        return -1;
      }
          q_ssl_ctx_set_verify(c->ssl_ctx, TYQ_SSL_VERIFY_PEER, NULL);
    }
    if (c->session_file) {
      if (!q_ctx_sess_set_new || !q_bio_new_file || !q_bio_free ||
          !q_pem_write_session || !q_pem_read_session || !q_ssl_set_session ||
          !q_ssl_session_free || !q_ssl_session_max_early ||
          !q_ssl_get_app_data) {
        ty_quic_set_err(c->err,
                        "OpenSSL session persistence is unavailable in this "
                        "libssl: a needed session entry point is missing");
        return -1;
      }
      q_ssl_ctx_ctrl(c->ssl_ctx, TYQ_SSL_CTRL_SET_SESS_CACHE_MODE,
                     TYQ_SSL_SESS_CACHE_CLIENT | TYQ_SSL_SESS_CACHE_NO_INTERNAL,
                     NULL);
      q_ctx_sess_set_new(c->ssl_ctx, ty_quic_new_session_cb);
    }
  }
    c->ssl = q_ssl_new(c->ssl_ctx);
  if (!c->ssl) {
    ty_quic_ssl_err(c, "SSL_new");
    return -1;
  }
    q_ossl_ctx_set_ssl(c->ossl_ctx, c->ssl);
  if (c->is_server) {
    if (q_ossl_configure_server(c->ssl) != 0) {
      ty_quic_set_err(c->err, "ngtcp2_crypto_ossl_configure_server_session failed");
      return -1;
    }
    q_ssl_set_app_data(c->ssl, 0, &c->conn_ref);
    q_ssl_set_accept_state(c->ssl);
    if (q_ssl_set_quic_early) q_ssl_set_quic_early(c->ssl, 1);
  } else {
      if (q_ossl_configure_client(c->ssl) != 0) {
      ty_quic_set_err(c->err, "ngtcp2_crypto_ossl_configure_client_session failed");
      return -1;
    }
      q_ssl_set_app_data(c->ssl, 0, &c->conn_ref);
    q_ssl_set_connect_state(c->ssl);
    static const unsigned char alpn[] = {2, 'h', '3'};
      q_ssl_set_alpn(c->ssl, alpn, (unsigned int)sizeof alpn);
    if (sni && sni[0]) {
      q_ssl_ctrl(c->ssl, TYQ_SSL_CTRL_SET_TLSEXT_HOSTNAME,
                 TYQ_SSL_CTRL_SET_TLSEXT_HOSTNAME_LARG, (char *)sni);
    }
    if (c->session_file) {
      /* Offer the stored session, if one is there: a missing or
         unreadable file is simply a first connection. Early data is
         armed only when the session allows it and this OpenSSL has
         the QUIC early-data entry point; the stored transport
         parameters are decoded by the caller once ngtcp2 exists. */
      BIO *bio = q_bio_new_file(c->session_file, "r");
      if (bio) {
        SSL_SESSION *session = q_pem_read_session(bio, NULL, 0, NULL);
        q_bio_free(bio);
        if (session) {
          if (q_ssl_set_session(c->ssl, session) == 1) {
            c->session_loaded = 1;
            if (q_ssl_session_max_early(session) > 0 && q_ssl_set_quic_early &&
                q_ssl_set_quic_early(c->ssl, 1) == 1) {
              c->early_possible = 1;
            }
          }
          q_ssl_session_free(session);
        }
      }
    }
  }
  return 0;
}

static void ty_quic_free_conn_handles(tyq_conn *c);

/* Frees the whole handle set on failure: a half-configured context
   must not survive into the next attempt, where the impl would
   skip loading the certificate because a context is already
   present. Callers that also drop the entry (creation failure)
   find the pointers already null and free nothing twice. */
static int ty_quic_setup_ssl(tyq_conn *c, const char *sni, const char *trust) {
  int rv = ty_quic_setup_ssl_impl(c, sni, trust);
  if (rv != 0) ty_quic_free_conn_handles(c);
  return rv;
}

/* The registry id is captured under the lock: reading the count
   after the fact could name another thread's entry. */
static tyq_conn *ty_quic_conn_new_entry(int64_t *my_id) {
  tyq_conn *c = (tyq_conn *)calloc(1, sizeof *c);
  if (!c) return NULL;
  c->fd = -1;
  typlat_mutex_lock(&ty_quic_lock);
  tyq_conn **nc =
      (tyq_conn **)realloc(ty_quic_conns, (size_t)(ty_quic_nconn + 1) * sizeof *nc);
  if (!nc) {
    typlat_mutex_unlock(&ty_quic_lock);
    free(c);
    return NULL;
  }
  ty_quic_conns = nc;
  ty_quic_conns[ty_quic_nconn++] = c;
  *my_id = ty_quic_nconn;
  typlat_mutex_unlock(&ty_quic_lock);
  return c;
}

static void ty_quic_free_conn_handles_keep_ctx(tyq_conn *c, int keep_ctx) {
  /* ngtcp2_conn_del first: its delete-crypto callbacks run contexts
     owned by the ossl ctx (and the SSL it is linked to), so freeing
     either of those first is a use-after-free. Then the ossl ctx,
     the SSL, and finally the SSL_CTX. */
  if (c->conn) {
    q_conn_del(c->conn);
    c->conn = NULL;
  }
  if (c->ossl_ctx) {
    q_ossl_ctx_del(c->ossl_ctx);
    c->ossl_ctx = NULL;
  }
  if (c->ssl) {
    q_ssl_set_app_data(c->ssl, 0, NULL);
    q_ssl_free(c->ssl);
    c->ssl = NULL;
  }
  if (c->ssl_ctx && !keep_ctx) {
    q_ssl_ctx_free(c->ssl_ctx);
    c->ssl_ctx = NULL;
  }
}

static void ty_quic_free_conn_handles(tyq_conn *c) {
  ty_quic_free_conn_handles_keep_ctx(c, 0);
}

#if !defined(_WIN32)
/* Creation-failure cleanup for a registry entry no caller owns yet:
   free every handle and the fd, release the entry strings and
   stream storage, and mark it closed, so a failed attempt leaks
   nothing and its id stays valid-but-dead with the error text
   readable. The entry itself stays in the registry. */
static void ty_quic_abandon_conn(tyq_conn *c) {
  ty_quic_free_conn_handles(c);
  if (c->fd >= 0) {
    close(c->fd);
    c->fd = -1;
  }
  free(c->cert_file);
  c->cert_file = NULL;
  free(c->key_file);
  c->key_file = NULL;
  free(c->session_file);
  c->session_file = NULL;
  free(c->tp_file);
  c->tp_file = NULL;
  free(c->saved_token);
  c->saved_token = NULL;
  c->saved_tokenlen = 0;
  size_t left = c->nstreams;
  while (left > 0) {
    tyq_stream *st = c->streams[c->nstreams - left];
    free(st->in);
    free(st->out);
    free(st);
    left--;
  }
  free(c->streams);
  c->streams = NULL;
  c->nstreams = 0;
  free(c->peer_queue);
  c->peer_queue = NULL;
  c->peer_head = c->peer_len = c->peer_cap = 0;
  c->closed = 1;
}
#endif

/* Retire a server entry's current connection so the next Initial can
   create a fresh one on the same socket. With keep_ctx the SSL_CTX
   (and its session-ticket keys) survives into the next connection;
   without it the next setup reloads the certificate fresh. Stream
   objects belong to the retired connection and go with it. */
static void ty_quic_reset_server_conn(tyq_conn *c, int keep_ctx) {
  ty_quic_free_conn_handles_keep_ctx(c, keep_ctx);
  for (size_t i = 0; i < c->nstreams; i++) {
    free(c->streams[i]->in);
    free(c->streams[i]->out);
    free(c->streams[i]);
  }
  free(c->streams);
  c->streams = NULL;
  c->nstreams = 0;
  c->peer_head = 0;
  c->peer_len = 0;
  free(c->saved_token);
  c->saved_token = NULL;
  c->saved_tokenlen = 0;
  c->saved_odcid_present = 0;
  c->peer_scid_present = 0;
  c->conn_created = 0;
  c->handshake_seen = 0;
  c->tx_key_seen = 0;
  c->generation++;
  c->events = 0;
  c->err[0] = '\0';
}

static int ty_quic_resolve(const char *host, int port, struct sockaddr_storage *out,
                           socklen_t *outlen) {
  char portbuf[16];
  snprintf(portbuf, sizeof portbuf, "%d", port);
  struct addrinfo hints;
  memset(&hints, 0, sizeof hints);
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_DGRAM;
  struct addrinfo *res = NULL;
  int rv = getaddrinfo(host, portbuf, &hints, &res);
  if (rv != 0 || !res) return -1;
  memcpy(out, res->ai_addr, res->ai_addrlen);
  *outlen = res->ai_addrlen;
  freeaddrinfo(res);
  return 0;
}

static int ty_quic_send_packet(tyq_conn *c, const uint8_t *pkt, size_t len) {
  ssize_t n;
  if (c->is_server || c->conn_created) {
    n = sendto(c->fd, pkt, len, 0, (struct sockaddr *)&c->remote, c->remote_len);
  } else {
    n = send(c->fd, pkt, len, 0);
  }
  return n == (ssize_t)len ? 0 : -1;
}

/* Flush everything ngtcp2 wants to send: queued stream bytes first (one
   packet per writev_stream call, no coalescing), then bare packets
   (handshake CRYPTO, ACKs) through stream -1. Returns 0, or -1 with the
   connection's err text set when ngtcp2 refuses. */
static int ty_quic_flush(tyq_conn *c) {
  if (!c->conn) return 0;
  uint8_t buf[4096];
  for (int round = 0; round < 64; round++) {
    int progress = 0;
    for (size_t i = 0; i < c->nstreams; i++) {
      tyq_stream *s = c->streams[i];
      if (s->shut_wr || s->reset) continue;
      size_t pending = s->out_len - s->out_pos;
      int want_fin = s->want_fin && !s->fin_sent && pending == 0;
      if (pending == 0 && !want_fin) continue;
      tyq_vec vec;
      vec.base = s->out + s->out_pos;
      vec.len = pending;
      tyq_ssize pdatalen = -1;
      tyq_path path = ty_quic_path_of(c);
      tyq_pkt_info pi;
      memset(&pi, 0, sizeof pi);
      uint32_t flags = want_fin ? TYQ_WRITE_STREAM_FLAG_FIN : 0;
      tyq_ssize n = q_write_stream(c->conn, &path, TYQ_PKT_INFO_VERSION, &pi, buf,
                                   sizeof buf, &pdatalen, flags, s->id,
                                   pending ? &vec : NULL, pending ? 1 : 0,
                                   ty_quic_now());
      if (n < 0) {
        if (n == TYQ_ERR_DRAINING || n == TYQ_ERR_CLOSING) return 0;
        if (n == TYQ_ERR_STREAM_DATA_BLOCKED || n == TYQ_ERR_STREAM_SHUT_WR) {
          if (n == TYQ_ERR_STREAM_SHUT_WR) s->shut_wr = 1;
          continue;
        }
        char msg[256];
        snprintf(msg, sizeof msg, "ngtcp2_conn_writev_stream: %s",
                 q_strerror((int)n));
        ty_quic_set_err(c->err, msg);
        return -1;
      }
      if (pdatalen > 0) {
        s->out_pos += (size_t)pdatalen;
        /* Same compaction as the read side: the length stays the
           unsent count. */
        if (s->out_pos > 0 && s->out_len > s->out_pos) {
          memmove(s->out, s->out + s->out_pos, s->out_len - s->out_pos);
          s->out_len -= s->out_pos;
          s->out_pos = 0;
        }
        progress = 1;
        if (s->out_pos == s->out_len) {
          s->out_pos = 0;
          s->out_len = 0;
          free(s->out);
          s->out = NULL;
        }
      }
      if (n > 0 && want_fin && (pdatalen == 0 || vec.len == 0)) s->fin_sent = 1;
      if (n > 0) {
        if (ty_quic_send_packet(c, buf, (size_t)n) < 0) {
          ty_quic_set_err(c->err, "cannot send QUIC packet over UDP");
          return -1;
        }
        progress = 1;
      }
    }
    tyq_path path = ty_quic_path_of(c);
    tyq_pkt_info pi;
    memset(&pi, 0, sizeof pi);
    tyq_ssize pdatalen = -1;
    tyq_ssize n = q_write_stream(c->conn, &path, TYQ_PKT_INFO_VERSION, &pi, buf,
                                 sizeof buf, &pdatalen, 0, -1, NULL, 0,
                                 ty_quic_now());
    /* A peer that sent CONNECTION_CLOSE leaves this side draining:
       ngtcp2 refuses further writes with ERR_DRAINING, which is a
       normal end of this connection (a server entry then takes the
       next client's Initial), not a pump failure. */
    if (n == TYQ_ERR_DRAINING || n == TYQ_ERR_CLOSING) break;
    if (n < 0 && n != TYQ_ERR_STREAM_DATA_BLOCKED) {
      char msg[256];
      snprintf(msg, sizeof msg, "ngtcp2_conn_writev_stream: %s", q_strerror((int)n));
      ty_quic_set_err(c->err, msg);
      return -1;
    }
    if (n > 0) {
      if (ty_quic_send_packet(c, buf, (size_t)n) < 0) {
        ty_quic_set_err(c->err, "cannot send QUIC packet over UDP");
        return -1;
      }
      progress = 1;
    }
    if (!progress) break;
  }
  return 0;
}

static tyq_conn *ty_quic_create_server_conn_impl(tyq_conn *c, const tyq_pkt_hd *hd);

/* A failed creation frees the whole handle set, context included,
   so the next Initial starts from a freshly loaded certificate
   context instead of a half-configured one (see the
   ty_quic_setup_ssl wrapper). */
static tyq_conn *ty_quic_create_server_conn(tyq_conn *c, const tyq_pkt_hd *hd) {
  tyq_conn *r = ty_quic_create_server_conn_impl(c, hd);
  if (!r) ty_quic_free_conn_handles(c);
  return r;
}

static tyq_conn *ty_quic_create_server_conn_impl(tyq_conn *c, const tyq_pkt_hd *hd) {
  tyq_callbacks cb;
  ty_quic_fill_callbacks(c, &cb);
  tyq_settings settings;
  memset(&settings, 0, sizeof settings);
  q_settings_default(TYQ_SETTINGS_VERSION, &settings);
  settings.initial_ts = ty_quic_now();
  settings.no_pmtud = 1;
  settings.max_tx_udp_payload_size = 4096;
  if (c->saved_token && c->saved_tokenlen > 0) {
    settings.token = c->saved_token;
    settings.tokenlen = c->saved_tokenlen;
    settings.token_type = TYQ_TOKEN_TYPE_RETRY;
  }
  tyq_transport_params params;
  memset(&params, 0, sizeof params);
  ty_quic_fill_params(c, &params);
  if (c->saved_odcid_present) {
    params.original_dcid = c->saved_odcid;
    params.retry_scid = hd->dcid;
    params.retry_scid_present = 1;
  } else {
    params.original_dcid = hd->dcid;
  }
  params.original_dcid_present = 1;
  if (ty_quic_setup_ssl(c, NULL, NULL) < 0) return NULL;
  tyq_path path = ty_quic_path_of(c);
  tyq_cid scid;
  memset(&scid, 0, sizeof scid);
  scid.datalen = 18;
  if (q_rand_bytes(scid.data, (int)scid.datalen) != 1) {
    ty_quic_set_err(c->err, "RAND_bytes failed");
    return NULL;
  }
  int rv = q_server_new(&c->conn, &hd->scid, &scid, &path, hd->version,
                        TYQ_CALLBACKS_VERSION, &cb, TYQ_SETTINGS_VERSION, &settings,
                        TYQ_TP_VERSION, &params, NULL, c);
  if (rv != 0) {
    char msg[256];
    snprintf(msg, sizeof msg, "ngtcp2_conn_server_new: %s", q_strerror(rv));
    ty_quic_set_err(c->err, msg);
    return NULL;
  }
  q_set_native(c->conn, c->ossl_ctx);
  c->conn_created = 1;
  c->served_once = 1;
  c->peer_scid = hd->scid;
  c->peer_scid_present = 1;
  return c;
}

static int ty_quic_feed_packet(tyq_conn *c, const uint8_t *pkt, size_t len) {
  tyq_path path = ty_quic_path_of(c);
  tyq_pkt_info pi;
  memset(&pi, 0, sizeof pi);
  int rv = q_read_pkt(c->conn, &path, TYQ_PKT_INFO_VERSION, &pi, pkt, len,
                      ty_quic_now());
  if (rv == 0) return 0;
  if (rv == TYQ_ERR_DRAINING || rv == TYQ_ERR_CLOSING) return 0;
  if (rv == TYQ_ERR_DROP_CONN) return -2;
  char msg[512];
  const tyq_ccerr *ce = q_get_ccerr ? q_get_ccerr(c->conn) : NULL;
  snprintf(msg, sizeof msg, "ngtcp2_conn_read_pkt: %s tls_alert=%d ccerr_type=%d ccerr_code=%llu",
           q_strerror(rv), q_tls_alert ? q_tls_alert(c->conn) : -999,
           ce ? (int)ce->type : -999, ce ? (unsigned long long)ce->error_code : 0ULL);
  ty_quic_set_err(c->err, msg);
  return rv;
}

static int ty_quic_send_retry(tyq_conn *c, const tyq_pkt_hd *hd) {
  static const uint8_t secret[] = "teyru-quic-retry-secret-0123456";
  tyq_cid scid;
  memset(&scid, 0, sizeof scid);
  scid.datalen = 18;
  if (q_rand_bytes(scid.data, (int)scid.datalen) != 1) return -1;
  /* NGTCP2_CRYPTO_MAX_RETRY_TOKENLEN2 is 90+ bytes in 1.22; a 64-byte
     buffer here overflowed into adjacent stack on those builds. */
  uint8_t token[256];
  tyq_ssize tokenlen = q_retry_token2(token, secret, sizeof secret - 1, hd->version,
                                      (struct sockaddr *)&c->remote, c->remote_len,
                                      &scid, &hd->dcid,
                                      (uint64_t)(ty_quic_now() / 1000000000ULL));
  if (tokenlen < 0) return -1;
  uint8_t buf[4096];
  tyq_ssize n = q_write_retry(buf, sizeof buf, hd->version, &hd->scid, &scid,
                              &hd->dcid, token, (size_t)tokenlen);
  if (n < 0) return -1;
  return ty_quic_send_packet(c, buf, (size_t)n);
}

/* ---- Teyru entry points -------------------------------------------------- */

tystr *ty_quic_last_err(void) {
  char buf[sizeof ty_quic_global_err];
  typlat_mutex_lock(&ty_quic_lock);
  memcpy(buf, ty_quic_global_err, sizeof buf);
  typlat_mutex_unlock(&ty_quic_lock);
  return ty_str_new(buf, (int64_t)strlen(buf));
}

tystr *ty_quic_err(int64_t id) {
  tyq_conn *c = ty_quic_conn_of(id);
  if (!c) return ty_quic_last_err();
  char buf[512];
  typlat_mutex_lock(&ty_quic_lock);
  snprintf(buf, sizeof buf, "%s", c->err[0] ? c->err : ty_quic_global_err);
  typlat_mutex_unlock(&ty_quic_lock);
  return ty_str_new(buf, (int64_t)strlen(buf));
}

int32_t ty_quic_client_new(tystr *host, int32_t port, tystr *sni, tystr *trust,
                           tystr *session, tyarr *out) {
#if defined(_WIN32)
  (void)host; (void)port; (void)sni; (void)trust; (void)session; (void)out;
  snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
           "QUIC library not found: QUIC support is POSIX-only in this build");
  return -1;
#else
  if (ty_quic_load() < 0) return -1;
  const char *h = ty_quic_cstr(host);
  const char *sn = sni ? ty_quic_cstr(sni) : NULL;
  const char *tr = trust ? ty_quic_cstr(trust) : NULL;
  const char *sf = session ? ty_quic_cstr(session) : NULL;
  if (!h) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
             "QUIC host contains a NUL byte");
    return -1;
  }
  if (session && !sf) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
             "QUIC session file path contains a NUL byte");
    return -1;
  }
  int64_t my_id = 0;
  tyq_conn *c = ty_quic_conn_new_entry(&my_id);
  if (!c) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err, "out of memory");
    return -1;
  }
  c->is_server = 0;
  if (sf && sf[0]) {
    c->session_file = strdup(sf);
    size_t slen = strlen(sf);
    c->tp_file = (char *)malloc(slen + 4);
    if (!c->session_file || !c->tp_file) {
      snprintf(ty_quic_global_err, sizeof ty_quic_global_err, "out of memory");
      ty_quic_abandon_conn(c);
      return -1;
    }
    memcpy(c->tp_file, sf, slen);
    memcpy(c->tp_file + slen, ".tp", 4);
  }
  if (ty_quic_resolve(h, port, &c->remote, &c->remote_len) < 0) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
             "cannot resolve QUIC host %s", h);
    ty_quic_set_err(c->err, ty_quic_global_err);
    ty_quic_abandon_conn(c);
    return -1;
  }
  c->fd = socket(c->remote.ss_family, SOCK_DGRAM, 0);
  if (c->fd < 0) {
    snprintf(c->err, sizeof c->err, "cannot create UDP socket: %s", strerror(errno));
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err, "%s", c->err);
    ty_quic_abandon_conn(c);
    return -1;
  }
  memset(&c->local, 0, sizeof c->local);
  c->local.ss_family = c->remote.ss_family;
  if (bind(c->fd, (struct sockaddr *)&c->local, c->remote.ss_family == AF_INET6
                                                ? sizeof(struct sockaddr_in6)
                                                : sizeof(struct sockaddr_in)) < 0 ||
      connect(c->fd, (struct sockaddr *)&c->remote, c->remote_len) < 0) {
    snprintf(c->err, sizeof c->err, "cannot set up UDP socket: %s", strerror(errno));
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err, "%s", c->err);
    ty_quic_abandon_conn(c);
    return -1;
  }
  c->local_len = sizeof c->local;
  if (getsockname(c->fd, (struct sockaddr *)&c->local, &c->local_len) < 0) {
    c->local_len = c->remote.ss_family == AF_INET6 ? sizeof(struct sockaddr_in6)
                                                   : sizeof(struct sockaddr_in);
  }
  if (ty_quic_setup_ssl(c, sn && sn[0] ? sn : h, tr) < 0) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err, "%s", c->err);
    ty_quic_abandon_conn(c);
    return -1;
  }
  /* A numeric SNI is not a name; OpenSSL accepts it as-is and the
     upstream examples send "localhost" instead. Keep the caller's
     sn when given, else the host as given (loopback tests pass an
     explicit SNI or a name). */
  tyq_callbacks cb;
  ty_quic_fill_callbacks(c, &cb);
  tyq_settings settings;
  memset(&settings, 0, sizeof settings);
  q_settings_default(TYQ_SETTINGS_VERSION, &settings);
  settings.initial_ts = ty_quic_now();
  settings.no_pmtud = 1;
  settings.max_tx_udp_payload_size = 4096;
  tyq_transport_params params;
  memset(&params, 0, sizeof params);
  ty_quic_fill_params(c, &params);
  tyq_path path = ty_quic_path_of(c);
  tyq_cid dcid, scid;
  memset(&dcid, 0, sizeof dcid);
  memset(&scid, 0, sizeof scid);
  dcid.datalen = 18;
  scid.datalen = 18;
  if (q_rand_bytes(dcid.data, (int)dcid.datalen) != 1 ||
      q_rand_bytes(scid.data, (int)scid.datalen) != 1) {
    ty_quic_set_err(c->err, "RAND_bytes failed");
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err, "%s", c->err);
    ty_quic_abandon_conn(c);
    return -1;
  }
  int rv = q_client_new(&c->conn, &dcid, &scid, &path, TYQ_PROTO_VER_V1,
                        TYQ_CALLBACKS_VERSION, &cb, TYQ_SETTINGS_VERSION, &settings,
                        TYQ_TP_VERSION, &params, NULL, c);
  if (rv != 0) {
    char msg[256];
    snprintf(msg, sizeof msg, "ngtcp2_conn_client_new: %s", q_strerror(rv));
    ty_quic_set_err(c->err, msg);
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err, "%s", c->err);
    ty_quic_abandon_conn(c);
    return -1;
  }
  q_set_native(c->conn, c->ossl_ctx);
  c->conn_created = 1;
  if (c->session_loaded && c->early_possible && c->tp_file) {
    /* Arm 0-RTT before the first flush sends the ClientHello: the
       stored transport parameters tell ngtcp2 what the server
       offered last time, and it installs the 0-RTT keys. A missing
       or undecodable file simply means no early data this time. */
    FILE *f = fopen(c->tp_file, "rb");
    if (f) {
      uint8_t tpbuf[4096];
      size_t tpn = fread(tpbuf, 1, sizeof tpbuf, f);
      fclose(f);
      if (tpn > 0 && q_decode_0rtt_tp &&
          q_decode_0rtt_tp(c->conn, tpbuf, tpn) == 0) {
        c->early_attempted = 1;
      }
    }
  }
  if (ty_quic_out_id(out, my_id) < 0) {
    ty_quic_abandon_conn(c);
    return -1;
  }
  if (ty_quic_flush(c) < 0) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err, "%s", c->err);
    ty_quic_abandon_conn(c);
    return -1;
  }
  return 0;
#endif
}

int32_t ty_quic_server_new(tystr *host, int32_t port, tystr *cert, tystr *key,
                           tyarr *out) {
#if defined(_WIN32)
  (void)host; (void)port; (void)cert; (void)key; (void)out;
  snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
           "QUIC library not found: QUIC support is POSIX-only in this build");
  return -1;
#else
  if (ty_quic_load() < 0) return -1;
  const char *h = ty_quic_cstr(host);
  const char *cf = ty_quic_cstr(cert);
  const char *kf = ty_quic_cstr(key);
  if (!h || !cf || !kf) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
             "QUIC server path contains a NUL byte");
    return -1;
  }
  int64_t my_id = 0;
  tyq_conn *c = ty_quic_conn_new_entry(&my_id);
  if (!c) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err, "out of memory");
    return -1;
  }
  c->is_server = 1;
  c->cert_file = strdup(cf);
  c->key_file = strdup(kf);
  if (!c->cert_file || !c->key_file) {
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err, "out of memory");
    ty_quic_abandon_conn(c);
    return -1;
  }
  struct sockaddr_storage addr;
  socklen_t addrlen = 0;
  memset(&addr, 0, sizeof addr);
  if (h[0]) {
    if (ty_quic_resolve(h, port, &addr, &addrlen) < 0) {
      snprintf(c->err, sizeof c->err, "cannot resolve QUIC host %s", h);
      snprintf(ty_quic_global_err, sizeof ty_quic_global_err, "%s", c->err);
      ty_quic_abandon_conn(c);
      return -1;
    }
  } else {
    addr.ss_family = AF_INET;
    if (port == 0) {
      addr.ss_family = AF_INET;
    }
    struct sockaddr_in *sin = (struct sockaddr_in *)&addr;
    sin->sin_port = htons((uint16_t)port);
    sin->sin_addr.s_addr = htonl(INADDR_ANY);
    addrlen = sizeof *sin;
  }
  /* A port-0 bind with an explicit host: zero the port after resolve. */
  if (port == 0 && h[0]) {
    if (addr.ss_family == AF_INET) {
      ((struct sockaddr_in *)&addr)->sin_port = 0;
    } else if (addr.ss_family == AF_INET6) {
      ((struct sockaddr_in6 *)&addr)->sin6_port = 0;
    }
  }
  c->fd = socket(addr.ss_family, SOCK_DGRAM, 0);
  if (c->fd < 0 || bind(c->fd, (struct sockaddr *)&addr, addrlen) < 0) {
    snprintf(c->err, sizeof c->err, "cannot bind QUIC UDP socket: %s", strerror(errno));
    snprintf(ty_quic_global_err, sizeof ty_quic_global_err, "%s", c->err);
    ty_quic_abandon_conn(c);
    return -1;
  }
  c->local_len = sizeof c->local;
  if (getsockname(c->fd, (struct sockaddr *)&c->local, &c->local_len) < 0) {
    memcpy(&c->local, &addr, addrlen);
    c->local_len = addrlen;
  }
  if (ty_quic_out_id(out, my_id) < 0) {
    ty_quic_abandon_conn(c);
    return -1;
  }
  return 0;
#endif
}

int64_t ty_quic_server_port(int64_t id) {
#if defined(_WIN32)
  (void)id;
  return -1;
#else
  tyq_conn *c = ty_quic_conn_of(id);
  if (!c || c->fd < 0) return -1;
  struct sockaddr_storage a;
  socklen_t len = sizeof a;
  if (getsockname(c->fd, (struct sockaddr *)&a, &len) < 0) return -1;
  if (a.ss_family == AF_INET) return ntohs(((struct sockaddr_in *)&a)->sin_port);
  if (a.ss_family == AF_INET6) return ntohs(((struct sockaddr_in6 *)&a)->sin6_port);
  return -1;
#endif
}

int32_t ty_quic_handshake_done(int64_t id) {
  tyq_conn *c = ty_quic_conn_of(id);
  if (!c || !c->conn) return 0;
  return (c->handshake_seen || c->tx_key_seen || q_handshake_completed(c->conn)) ? 1 : 0;
}

int32_t ty_quic_pump(int64_t id, int32_t timeout_ms) {
#if defined(_WIN32)
  (void)id; (void)timeout_ms;
  return -1;
#else
  tyq_conn *c;
  if (ty_quic_usable_conn(id, &c) < 0) return -1;
  c->events = 0;
  int flags = 0;
  tyq_tstamp deadline = ty_quic_now_ms() + (timeout_ms > 0 ? (uint64_t)timeout_ms : 0);
  uint8_t buf[65536];
  for (;;) {
    if (c->shutdown_flag) return flags;
    if (c->conn && ty_quic_flush(c) < 0) return -1;
    if (c->events & TYQ_EV_PEER_STREAM) flags |= TYQ_EV_PEER_STREAM;
    if (c->events & TYQ_EV_STREAM) flags |= TYQ_EV_STREAM;
    if (c->events & TYQ_EV_HANDSHAKE) flags |= TYQ_EV_HANDSHAKE;
    tyq_tstamp now = ty_quic_now_ms();
    if (now >= deadline && flags != 0) break;
    if (now >= deadline) break;
    int slice = (int)(deadline - now);
    if (slice > 25) slice = 25;
    if (c->conn) {
      tyq_tstamp expiry = q_get_expiry(c->conn);
      if (expiry != UINT64_MAX) {
        tyq_tstamp enow = ty_quic_now();
        if (expiry <= enow) {
          int rv = q_handle_expiry(c->conn, enow);
          if (rv == TYQ_ERR_IDLE_CLOSE) {
            ty_quic_set_err(c->err, "QUIC idle timeout");
            c->failed = 1;
            return -1;
          }
          if (rv < 0 && rv != TYQ_ERR_DRAINING && rv != TYQ_ERR_CLOSING) {
            char msg[256];
            snprintf(msg, sizeof msg, "ngtcp2_conn_handle_expiry: %s",
                     q_strerror(rv));
            ty_quic_set_err(c->err, msg);
            return -1;
          }
          continue;
        }
        uint64_t remain_ms = (uint64_t)(expiry - enow) / 1000000ULL;
        if (remain_ms < (uint64_t)slice) slice = remain_ms > 0 ? (int)remain_ms : 0;
      }
    }
    struct pollfd pfd;
    pfd.fd = c->fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, slice);
    if (pr < 0) {
      if (errno == EINTR) continue;
      ty_quic_set_err(c->err, "poll for QUIC packet failed");
      return -1;
    }
    if (pr == 0 || !(pfd.revents & POLLIN)) continue;
    struct sockaddr_storage from;
    socklen_t fromlen = sizeof from;
    ssize_t n;
    if (c->is_server) {
      n = recvfrom(c->fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &fromlen);
      if (n > 0) {
        memcpy(&c->remote, &from, fromlen);
        c->remote_len = fromlen;
      }
    } else {
      n = recv(c->fd, buf, sizeof buf, 0);
    }
    if (n <= 0) continue;
    flags |= TYQ_EV_PACKET;
    if (c->is_server && c->conn_created) {
      /* A new client's Initial (a DCID that is not the current
         peer's) retires the current connection; the packet then
         falls through to the creation seat below. */
      tyq_pkt_hd hd;
      memset(&hd, 0, sizeof hd);
      if (q_accept(&hd, buf, (size_t)n) == 0 && hd.type == TYQ_PKT_INITIAL &&
          c->peer_scid_present &&
          (hd.scid.datalen != c->peer_scid.datalen ||
           memcmp(hd.scid.data, c->peer_scid.data, hd.scid.datalen) != 0)) {
        ty_quic_reset_server_conn(c, 1);
      }
    }
    if (c->is_server && !c->conn_created) {
      tyq_pkt_hd hd;
      memset(&hd, 0, sizeof hd);
      if (q_accept(&hd, buf, (size_t)n) != 0) continue;
      memcpy(&c->remote, &from, fromlen);
      c->remote_len = fromlen;
      if (hd.tokenlen > 0 && hd.token) {
        free(c->saved_token);
        c->saved_token = (uint8_t *)malloc(hd.tokenlen);
        if (!c->saved_token) return -1;
        memcpy(c->saved_token, hd.token, hd.tokenlen);
        c->saved_tokenlen = hd.tokenlen;
      } else if (!c->served_once) {
        /* Address validation: the first Initial carries no token the
           server asked for, so answer Retry and wait for the second
           Initial, exactly as examples/server.cc does. */
        c->saved_odcid = hd.dcid;
        c->saved_odcid_present = 1;
        if (ty_quic_send_retry(c, &hd) == 0) continue;
      }
      /* Later connections reach here with no token and no Retry:
         a Retry would discard a resumed client's 0-RTT data, and
         this server issues no NEW_TOKENs (see the file header). */
      if (!ty_quic_create_server_conn(c, &hd)) {
        snprintf(ty_quic_global_err, sizeof ty_quic_global_err, "%s", c->err);
        return -1;
      }
    }
    if (!c->conn) continue;
    int rv = ty_quic_feed_packet(c, buf, (size_t)n);
    if (rv == TYQ_ERR_RETRY && c->is_server) {
      /* ngtcp2 asked for address validation after all: retry, drop
         this connection object, and take the next Initial fresh. */
      tyq_pkt_hd hd;
      memset(&hd, 0, sizeof hd);
      if (q_accept(&hd, buf, (size_t)n) == 0) (void)ty_quic_send_retry(c, &hd);
      /* Ctx goes too: nothing was issued on this attempt, and the
         next Initial reloads the certificate fresh. */
      ty_quic_reset_server_conn(c, 0);
      c->served_once = 0;
      continue;
    }
    if (rv == -2) continue;
    if (rv < 0) return -1;
    if (c->events & TYQ_EV_PEER_STREAM) flags |= TYQ_EV_PEER_STREAM;
    if (c->events & TYQ_EV_STREAM) flags |= TYQ_EV_STREAM;
    if (c->events & TYQ_EV_HANDSHAKE) flags |= TYQ_EV_HANDSHAKE;
    /* One packet per pump call: the Teyru side re-enters pump to let
       its parser run between packets, which is also what keeps a
       single-threaded loopback honest about progress. */
    break;
  }
  return flags;
#endif
}

int32_t ty_quic_shutdown(int64_t id) {
  tyq_conn *c = ty_quic_conn_of(id);
  if (!c) return -1;
  c->shutdown_flag = 1;
  return 0;
}

int32_t ty_quic_open_stream(int64_t id, int32_t uni, tyarr *out) {
  tyq_conn *c;
  if (ty_quic_usable_conn(id, &c) < 0) return -1;
  if (!c->conn) {
    ty_quic_set_err(c->err, "QUIC connection is not established yet");
    return -1;
  }
  int64_t stream_id = -1;
  int rv = uni ? q_open_uni(c->conn, &stream_id, NULL)
               : q_open_bidi(c->conn, &stream_id, NULL);
  if (rv != 0) {
    char msg[256];
    snprintf(msg, sizeof msg, "open QUIC stream: %s", q_strerror(rv));
    ty_quic_set_err(c->err, msg);
    return rv == TYQ_ERR_STREAM_ID_BLOCKED ? -2 : -1;
  }
  tyq_stream *s = ty_quic_stream_find_or_new(c, stream_id);
  if (!s) {
    ty_quic_set_err(c->err, "out of memory");
    return -1;
  }
  q_set_stream_ud(c->conn, stream_id, s);
  return ty_quic_out_id(out, stream_id);
}

int32_t ty_quic_next_peer_stream(int64_t id, tyarr *out) {
  tyq_conn *c;
  if (ty_quic_usable_conn(id, &c) < 0) return -1;
  if (c->peer_head >= c->peer_len) return 0;
  int64_t stream_id = c->peer_queue[c->peer_head++];
  if (c->peer_head == c->peer_len) {
    c->peer_head = 0;
    c->peer_len = 0;
  }
  if (ty_quic_out_id(out, stream_id) < 0) return -1;
  return 1;
}

int32_t ty_quic_stream_state(int64_t id, int64_t stream_id) {
  tyq_conn *c;
  if (ty_quic_usable_conn(id, &c) < 0) return -1;
  tyq_stream *s = ty_quic_stream_of(c, stream_id);
  if (!s) return 0;
  int st = 0;
  if (s->in_len > s->in_pos) st |= TYQ_ST_DATA;
  if (s->fin) st |= TYQ_ST_FIN;
  if (s->reset) st |= TYQ_ST_RESET;
  return st;
}

int32_t ty_quic_stream_read(int64_t id, int64_t stream_id, tyarr *bytes, int32_t off,
                            int32_t len) {
  tyq_conn *c;
  if (ty_quic_usable_conn(id, &c) < 0) return -1;
  tyq_stream *s = ty_quic_stream_of(c, stream_id);
  if (!s) return 0;
  if (!bytes || bytes->esize != 1 || off < 0 || len < 0 ||
      (int64_t)off + len > bytes->len) {
    ty_quic_set_err(c->err, "QUIC read buffer out of range");
    return -1;
  }
  size_t avail = s->in_len - s->in_pos;
  size_t n = avail < (size_t)len ? avail : (size_t)len;
  if (n > 0) {
    memcpy(bytes->data + off, s->in + s->in_pos, n);
    s->in_pos += n;
    /* Compact the consumed prefix away, keeping the length the
       unconsumed count the append cap checks. */
    if (s->in_pos > 0 && s->in_len > s->in_pos) {
      memmove(s->in, s->in + s->in_pos, s->in_len - s->in_pos);
      s->in_len -= s->in_pos;
      s->in_pos = 0;
    }
    if (s->in_pos == s->in_len) {
      s->in_pos = 0;
      s->in_len = 0;
    }
    return (int32_t)n;
  }
  if (s->fin || s->reset) return -1;
  return 0;
}

int32_t ty_quic_stream_write(int64_t id, int64_t stream_id, tyarr *bytes, int32_t off,
                             int32_t len) {
  tyq_conn *c;
  if (ty_quic_usable_conn(id, &c) < 0) return -1;
  tyq_stream *s = ty_quic_stream_of(c, stream_id);
  if (!s) s = ty_quic_stream_find_or_new(c, stream_id);
  if (!s) {
    ty_quic_set_err(c->err, "out of memory");
    return -1;
  }
  if (!bytes || bytes->esize != 1 || off < 0 || len < 0 ||
      (int64_t)off + len > bytes->len) {
    ty_quic_set_err(c->err, "QUIC write buffer out of range");
    return -1;
  }
  if (len > 0 &&
      ty_quic_buf_append(&s->out, &s->out_len, (const uint8_t *)bytes->data + off,
                         (size_t)len) < 0) {
    ty_quic_set_err(c->err, ty_quic_global_err[0] ? ty_quic_global_err
                                                  : "out of memory");
    return -1;
  }
  return 0;
}

int32_t ty_quic_stream_fin(int64_t id, int64_t stream_id) {
  tyq_conn *c;
  if (ty_quic_usable_conn(id, &c) < 0) return -1;
  tyq_stream *s = ty_quic_stream_of(c, stream_id);
  if (!s) return -1;
  s->want_fin = 1;
  return 0;
}

int32_t ty_quic_stream_reset(int64_t id, int64_t stream_id, int64_t code) {
  tyq_conn *c;
  if (ty_quic_usable_conn(id, &c) < 0) return -1;
  tyq_stream *s = ty_quic_stream_of(c, stream_id);
  if (!s) return 0;
  s->reset = 1;
  s->reset_code = (uint64_t)code;
  if (c->conn) {
    q_shutdown_stream(c->conn, 0, stream_id, (uint64_t)code);
  }
  return 0;
}

int32_t ty_quic_stream_is_reset(int64_t id, int64_t stream_id) {
  tyq_conn *c = ty_quic_conn_of(id);
  if (!c) return 0;
  tyq_stream *s = ty_quic_stream_of(c, stream_id);
  return s && s->reset ? 1 : 0;
}

int64_t ty_quic_stream_reset_code(int64_t id, int64_t stream_id) {
  tyq_conn *c = ty_quic_conn_of(id);
  if (!c) return 0;
  tyq_stream *s = ty_quic_stream_of(c, stream_id);
  return s ? (int64_t)s->reset_code : 0;
}

/* Early-data status bits (TYQ_EARLY_*): session resumption offered,
   accepted, rejected, ticket stored. Zero on a connection that never
   had a session file or offers no early data. */
int32_t ty_quic_early_data(int64_t id) {
  tyq_conn *c = ty_quic_conn_of(id);
  if (!c) return 0;
  int st = 0;
  if (c->early_attempted) st |= TYQ_EARLY_ATTEMPTED;
  if (c->early_accepted) st |= TYQ_EARLY_ACCEPTED;
  if (c->early_rejected_flag ||
      (c->conn && q_conn_get_tls_early_rejected &&
       q_conn_get_tls_early_rejected(c->conn))) {
    st |= TYQ_EARLY_REJECTED;
  }
  if (c->ticket_seen) st |= TYQ_EARLY_TICKET;
  return st;
}

int32_t ty_quic_close(int64_t id) {
#if defined(_WIN32)
  (void)id;
  return -1;
#else
  tyq_conn *c = ty_quic_conn_of(id);
  if (!c || c->closed) return 0;
  c->shutdown_flag = 1;
  if (c->conn) {
    tyq_ccerr ccerr;
    memset(&ccerr, 0, sizeof ccerr);
    q_ccerr_default(&ccerr);
    uint8_t buf[4096];
    tyq_path path = ty_quic_path_of(c);
    tyq_pkt_info pi;
    memset(&pi, 0, sizeof pi);
    tyq_ssize n = q_write_close(c->conn, &path, TYQ_PKT_INFO_VERSION, &pi, buf,
                                sizeof buf, &ccerr, ty_quic_now());
    if (n > 0) (void)ty_quic_send_packet(c, buf, (size_t)n);
  }
  ty_quic_free_conn_handles(c);
  if (c->fd >= 0) {
    close(c->fd);
    c->fd = -1;
  }
  free(c->cert_file);
  free(c->key_file);
  c->cert_file = NULL;
  c->key_file = NULL;
  free(c->session_file);
  free(c->tp_file);
  c->session_file = NULL;
  c->tp_file = NULL;
  free(c->saved_token);
  c->saved_token = NULL;
  c->saved_tokenlen = 0;
  for (size_t i = 0; i < c->nstreams; i++) {
    free(c->streams[i]->in);
    free(c->streams[i]->out);
    free(c->streams[i]);
  }
  free(c->streams);
  c->streams = NULL;
  c->nstreams = 0;
  free(c->peer_queue);
  c->peer_queue = NULL;
  c->peer_head = c->peer_len = c->peer_cap = 0;
  c->closed = 1;
  return 0;
#endif
}
/* Which ngtcp2 connection this entry currently serves: 0 for the
   first, incremented each time a server entry retires one for the
   next client's Initial. lib/74 uses it to rebuild its per-connection
   HTTP/3 state (streams, QPACK tables) on a reused server factory. */
int32_t ty_quic_generation(int64_t id) {
  tyq_conn *c = ty_quic_conn_of(id);
  return c ? c->generation : 0;
}

/* Client connection migration to a fresh local UDP socket (a new
   ephemeral port, same peer): ngtcp2_conn_initiate_immediate_migration
   starts path validation on the new path and switches to it without
   waiting; the next pump flushes the PATH_CHALLENGE on the new socket
   and the server, which re-reads the peer address from every packet,
   follows. Only a client with a live, handshake-complete connection
   can migrate -- ngtcp2 refuses by name otherwise. */
int32_t ty_quic_migrate(int64_t id) {
#if defined(_WIN32)
  (void)id;
  snprintf(ty_quic_global_err, sizeof ty_quic_global_err,
           "QUIC library not found: QUIC support is POSIX-only in this build");
  return -1;
#else
  tyq_conn *c;
  if (ty_quic_usable_conn(id, &c) < 0) return -1;
  if (c->is_server || !c->conn || c->fd < 0) {
    ty_quic_set_err(c->err, "only a client connection can migrate");
    return -1;
  }
  if (!c->handshake_seen && !c->tx_key_seen) {
    ty_quic_set_err(c->err,
                    "QUIC connection migration requires a completed handshake");
    return -1;
  }
  int nfd = socket(c->remote.ss_family, SOCK_DGRAM, 0);
  if (nfd < 0) {
    snprintf(c->err, sizeof c->err, "cannot create UDP socket for migration: %s",
             strerror(errno));
    return -1;
  }
  struct sockaddr_storage nlocal;
  socklen_t nlocal_len = 0;
  memset(&nlocal, 0, sizeof nlocal);
  nlocal.ss_family = c->remote.ss_family;
  if (bind(nfd, (struct sockaddr *)&nlocal,
           nlocal.ss_family == AF_INET6 ? sizeof(struct sockaddr_in6)
                                        : sizeof(struct sockaddr_in)) < 0 ||
      connect(nfd, (struct sockaddr *)&c->remote, c->remote_len) < 0) {
    snprintf(c->err, sizeof c->err, "cannot set up migration UDP socket: %s",
             strerror(errno));
    close(nfd);
    return -1;
  }
  nlocal_len = sizeof nlocal;
  if (getsockname(nfd, (struct sockaddr *)&nlocal, &nlocal_len) < 0) {
    nlocal_len = nlocal.ss_family == AF_INET6 ? sizeof(struct sockaddr_in6)
                                             : sizeof(struct sockaddr_in);
  }
  tyq_path path;
  memset(&path, 0, sizeof path);
  path.local.addr = (struct sockaddr *)&nlocal;
  path.local.addrlen = nlocal_len;
  path.remote.addr = (struct sockaddr *)&c->remote;
  path.remote.addrlen = c->remote_len;
  path.user_data = c;
  if (!q_initiate_immediate_migration) {
    ty_quic_set_err(c->err, "QUIC migration is not available in this ngtcp2");
    close(nfd);
    return -1;
  }
  int rv = q_initiate_immediate_migration(c->conn, &path, ty_quic_now());
  if (rv != 0) {
    char msg[256];
    snprintf(msg, sizeof msg, "ngtcp2_conn_initiate_immediate_migration: %s",
             q_strerror(rv));
    ty_quic_set_err(c->err, msg);
    close(nfd);
    return -1;
  }
  close(c->fd);
  c->fd = nfd;
  memcpy(&c->local, &nlocal, nlocal_len);
  c->local_len = nlocal_len;
  return 0;
#endif
}
