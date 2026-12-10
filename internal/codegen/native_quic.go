package codegen

// The native methods of the QUIC layer: lib/74_http3.teyru declares them in
// its Quic stub class and internal/runtime/src/tyrt_quic.c defines them. The
// convention is tyrt_sqlite.c's: handles are integer ids into the C
// registries, results that are not a code come back through a long[] the
// caller owns, and the error text stays in C behind Quic.err0/lastErr0 -- a
// function cannot answer both a result and the reason it failed.
//
// Unlike the TLS table this one gates nothing: tyrt_quic.c is compiled with
// every program (it links nothing -- it dlopens libngtcp2, the crypto-ossl
// backend and the OpenSSL slice at run time), so there is no reachability
// question for the build to answer.

// nativeQuicTable is registered the way native_sql.go's table is: through
// registerNativeNet, so the initializer runs after extraNative exists.
var nativeQuicTable = registerNativeNet(map[string]nativeFn{
	"Quic.lastErr0()": {
		fn:    "ty_quic_last_err",
		proto: "tystr *ty_quic_last_err(void)",
	},
	"Quic.err0(J)": {
		fn:    "ty_quic_err",
		proto: "tystr *ty_quic_err(int64_t)",
	},
	"Quic.clientNew0(String,I,String,String,String,AJ)": {
		fn:    "ty_quic_client_new",
		proto: "int32_t ty_quic_client_new(tystr *, int32_t, tystr *, tystr *, tystr *, tyarr *)",
	},
	"Quic.serverNew0(String,I,String,String,AJ)": {
		fn:    "ty_quic_server_new",
		proto: "int32_t ty_quic_server_new(tystr *, int32_t, tystr *, tystr *, tyarr *)",
	},
	"Quic.serverPort0(J)": {
		fn:    "ty_quic_server_port",
		proto: "int64_t ty_quic_server_port(int64_t)",
	},
	"Quic.pump0(J,I)": {
		fn:    "ty_quic_pump",
		proto: "int32_t ty_quic_pump(int64_t, int32_t)",
	},
	"Quic.shutdown0(J)": {
		fn:    "ty_quic_shutdown",
		proto: "int32_t ty_quic_shutdown(int64_t)",
	},
	"Quic.handshakeDone0(J)": {
		fn:    "ty_quic_handshake_done",
		proto: "int32_t ty_quic_handshake_done(int64_t)",
	},
	"Quic.earlyData0(J)": {
		fn:    "ty_quic_early_data",
		proto: "int32_t ty_quic_early_data(int64_t)",
	},
	"Quic.generation0(J)": {
		fn:    "ty_quic_generation",
		proto: "int32_t ty_quic_generation(int64_t)",
	},
	"Quic.migrate0(J)": {
		fn:    "ty_quic_migrate",
		proto: "int32_t ty_quic_migrate(int64_t)",
	},
	"Quic.openStream0(J,I,AJ)": {
		fn:    "ty_quic_open_stream",
		proto: "int32_t ty_quic_open_stream(int64_t, int32_t, tyarr *)",
	},
	"Quic.nextPeerStream0(J,AJ)": {
		fn:    "ty_quic_next_peer_stream",
		proto: "int32_t ty_quic_next_peer_stream(int64_t, tyarr *)",
	},
	"Quic.streamState0(J,J)": {
		fn:    "ty_quic_stream_state",
		proto: "int32_t ty_quic_stream_state(int64_t, int64_t)",
	},
	"Quic.streamRead0(J,J,AB,I,I)": {
		fn:    "ty_quic_stream_read",
		proto: "int32_t ty_quic_stream_read(int64_t, int64_t, tyarr *, int32_t, int32_t)",
	},
	"Quic.streamWrite0(J,J,AB,I,I)": {
		fn:    "ty_quic_stream_write",
		proto: "int32_t ty_quic_stream_write(int64_t, int64_t, tyarr *, int32_t, int32_t)",
	},
	"Quic.streamFin0(J,J)": {
		fn:    "ty_quic_stream_fin",
		proto: "int32_t ty_quic_stream_fin(int64_t, int64_t)",
	},
	"Quic.streamReset0(J,J,J)": {
		fn:    "ty_quic_stream_reset",
		proto: "int32_t ty_quic_stream_reset(int64_t, int64_t, int64_t)",
	},
	"Quic.streamIsReset0(J,J)": {
		fn:    "ty_quic_stream_is_reset",
		proto: "int32_t ty_quic_stream_is_reset(int64_t, int64_t)",
	},
	"Quic.streamResetCode0(J,J)": {
		fn:    "ty_quic_stream_reset_code",
		proto: "int64_t ty_quic_stream_reset_code(int64_t, int64_t)",
	},
	"Quic.close0(J)": {
		fn:    "ty_quic_close",
		proto: "int32_t ty_quic_close(int64_t)",
	},
})
