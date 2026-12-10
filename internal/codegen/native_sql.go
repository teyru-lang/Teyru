package codegen

// The native methods of the SQLite layer: lib/69_sql.teyru declares them and
// internal/runtime/src/tyrt_sqlite.c defines them. The convention is
// tyrt_proc.c's with one shape of its own: handles are integer ids into the
// C registries, results that are not a code come back through a long[] the
// caller owns, and the error text stays in C behind Sql.err0/lastErr0 -- a
// function cannot answer both a result and the reason it failed.
//
// Unlike the TLS table this one gates nothing: tyrt_sqlite.c is compiled
// with every program (it links nothing -- it dlopens libsqlite3 at run
// time), so there is no reachability question for the build to answer.

// nativeSqlTable is registered the way native_net.go's tables are: through
// registerNativeNet, so the initializer runs after extraNative exists.
var nativeSqlTable = registerNativeNet(map[string]nativeFn{
	"Sql.lastErr0()": {
		fn:    "ty_sql_last_err",
		proto: "tystr *ty_sql_last_err(void)",
	},
	"Sql.err0(I,J)": {
		fn:    "ty_sql_err",
		proto: "tystr *ty_sql_err(int32_t, int64_t)",
	},
	"Sql.open0(String,AJ)": {
		fn:    "ty_sql_open",
		proto: "int32_t ty_sql_open(tystr *, tyarr *)",
	},
	"Sql.closeConn0(J)": {
		fn:    "ty_sql_close_conn",
		proto: "int32_t ty_sql_close_conn(int64_t)",
	},
	"Sql.execConn0(J,String)": {
		fn:    "ty_sql_exec_conn",
		proto: "int32_t ty_sql_exec_conn(int64_t, tystr *)",
	},
	"Sql.prepareStmt0(J,String,AJ)": {
		fn:    "ty_sql_prepare_stmt",
		proto: "int32_t ty_sql_prepare_stmt(int64_t, tystr *, tyarr *)",
	},
	"Sql.stmtRun0(J,I,AJ)": {
		fn:    "ty_sql_stmt_run",
		proto: "int32_t ty_sql_stmt_run(int64_t, int32_t, tyarr *)",
	},
	"Sql.stmtClose0(J)": {
		fn:    "ty_sql_stmt_close",
		proto: "int32_t ty_sql_stmt_close(int64_t)",
	},
	"Sql.bindText0(J,I,String)": {
		fn:    "ty_sql_bind_text",
		proto: "int32_t ty_sql_bind_text(int64_t, int32_t, tystr *)",
	},
	"Sql.bindLong0(J,I,J)": {
		fn:    "ty_sql_bind_long",
		proto: "int32_t ty_sql_bind_long(int64_t, int32_t, int64_t)",
	},
	"Sql.bindDouble0(J,I,D)": {
		fn:    "ty_sql_bind_double",
		proto: "int32_t ty_sql_bind_double(int64_t, int32_t, double)",
	},
	"Sql.bindNull0(J,I)": {
		fn:    "ty_sql_bind_null",
		proto: "int32_t ty_sql_bind_null(int64_t, int32_t)",
	},
	"Sql.bindObject0(J,I,Object)": {
		fn:    "ty_sql_bind_object",
		proto: "int32_t ty_sql_bind_object(int64_t, int32_t, void *)",
	},
	"Sql.rsNext0(J)": {
		fn:    "ty_sql_rs_next",
		proto: "int32_t ty_sql_rs_next(int64_t)",
	},
	"Sql.rsCheckRow0(J)": {
		fn:    "ty_sql_rs_check_row",
		proto: "int32_t ty_sql_rs_check_row(int64_t)",
	},
	"Sql.rsColIndex0(J,String,AJ)": {
		fn:    "ty_sql_rs_col_index",
		proto: "int32_t ty_sql_rs_col_index(int64_t, tystr *, tyarr *)",
	},
	"Sql.rsCheckCol0(J,I)": {
		fn:    "ty_sql_rs_check_col",
		proto: "int32_t ty_sql_rs_check_col(int64_t, int32_t)",
	},
	"Sql.rsGetString0(J,I)": {
		fn:    "ty_sql_rs_get_string",
		proto: "tystr *ty_sql_rs_get_string(int64_t, int32_t)",
	},
	"Sql.rsGetLong0(J,I)": {
		fn:    "ty_sql_rs_get_long",
		proto: "int64_t ty_sql_rs_get_long(int64_t, int32_t)",
	},
	"Sql.rsGetDouble0(J,I)": {
		fn:    "ty_sql_rs_get_double",
		proto: "double ty_sql_rs_get_double(int64_t, int32_t)",
	},
	"Sql.rsGetObject0(J,I)": {
		fn:    "ty_sql_rs_get_object",
		proto: "void *ty_sql_rs_get_object(int64_t, int32_t)",
	},
	"Sql.rsWasNull0(J)": {
		fn:    "ty_sql_rs_was_null",
		proto: "int32_t ty_sql_rs_was_null(int64_t)",
	},
	"Sql.rsClose0(J)": {
		fn:    "ty_sql_rs_close",
		proto: "int32_t ty_sql_rs_close(int64_t)",
	},
})
