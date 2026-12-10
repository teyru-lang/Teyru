/* tyrt_sqlite.c - SQLite through a JDBC-shaped surface (lib/69_sql.teyru).
 *
 * There is no sqlite3.h on many build machines and no reason to link against
 * libsqlite3 at build time, so the library is loaded with dlopen and every
 * SQLite entry point used here is resolved through a function pointer with a
 * local declaration. A program therefore carries no link dependency on
 * SQLite: if libsqlite3.so.0 is absent at run time, sql_load fails once and
 * every entry point turns that into the named SQLException its Teyru caller
 * builds from sql_last_err -- never a crash and never a fake connection.
 *
 * dlopen lives in libc on glibc 2.34 and later and in libSystem on macOS, so
 * this file needs no -ldl. On Windows there is no POSIX dlopen here and the
 * load fails by name: SQLite support is POSIX-only in this build, and a
 * program that asks for it on Windows gets the same named rejection a Linux
 * box without the library gets.
 *
 * Handles never reach Teyru code. sqlite3 and sqlite3_stmt pointers live in
 * the three registries below, keyed by the small integer ids the Teyru side
 * holds; an id of 0 is invalid, and a closed entry is kept (with a NULL
 * handle) so a stale id answers an error instead of reusing a freed slot.
 * The registries are plain malloc'd arrays: they hold no GC objects, and no
 * helper allocates a Teyru object while a registry pointer is the only thing
 * keeping a row alive -- the TEXT/BLOB bytes are copied out of the statement
 * before ty_str_new or ty_alloc_arr runs, and sqlite itself is called with
 * SQLITE_TRANSIENT so it copies bound text rather than borrowing a string
 * the collector might move.
 *
 * Errors follow the house convention: a negative answer is a failure, and
 * the message is the entry's err text (sqlite's own errmsg for a database
 * failure, so "no such table: t" reaches the caller unchanged), read back
 * through ty_sql_err. Load and open failures have no entry yet, so they set
 * the one global text ty_sql_last_err answers with.
 */
#include "tyrt.h"

#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <dlfcn.h>
#endif

/* Boxing helpers are defined in tyrt.c and not declared in tyrt.h, the same
   situation the native table's per-call-site prototypes exist for. */
void *ty_box_int(int32_t v);
void *ty_box_long(int64_t v);
void *ty_box_bool(int32_t v);
void *ty_box_double(double v);
void *ty_box_float(float v);

/* ---- the slice of the SQLite C API this file uses, declared locally ------ */

typedef struct tysq tysq;
typedef struct tysq_stmt tysq_stmt;

typedef int (*tysq_open_fn)(const char *filename, tysq **db);
typedef int (*tysq_close_fn)(tysq *db);
typedef int (*tysq_prepare_fn)(tysq *db, const char *sql, int nbyte, tysq_stmt **stmt,
                                 const char **tail);
typedef int (*tysq_step_fn)(tysq_stmt *stmt);
typedef int (*tysq_reset_fn)(tysq_stmt *stmt);
typedef int (*tysq_finalize_fn)(tysq_stmt *stmt);
typedef int (*tysq_column_count_fn)(tysq_stmt *stmt);
typedef int (*tysq_column_type_fn)(tysq_stmt *stmt, int col);
typedef int64_t (*tysq_column_int64_fn)(tysq_stmt *stmt, int col);
typedef double (*tysq_column_double_fn)(tysq_stmt *stmt, int col);
typedef const unsigned char *(*tysq_column_text_fn)(tysq_stmt *stmt, int col);
typedef const void *(*tysq_column_blob_fn)(tysq_stmt *stmt, int col);
typedef int (*tysq_column_bytes_fn)(tysq_stmt *stmt, int col);
typedef const char *(*tysq_column_name_fn)(tysq_stmt *stmt, int col);
typedef int (*tysq_bind_text_fn)(tysq_stmt *stmt, int idx, const char *text, int nbyte,
                                   void (*destroy)(void *));
typedef int (*tysq_bind_int64_fn)(tysq_stmt *stmt, int idx, int64_t v);
typedef int (*tysq_bind_double_fn)(tysq_stmt *stmt, int idx, double v);
typedef int (*tysq_bind_null_fn)(tysq_stmt *stmt, int idx);
typedef int (*tysq_bind_count_fn)(tysq_stmt *stmt);
typedef int (*tysq_changes_fn)(tysq *db);
typedef const char *(*tysq_errmsg_fn)(tysq *db);

static tysq_open_fn sq_open;
static tysq_close_fn sq_close;
static tysq_prepare_fn sq_prepare;
static tysq_step_fn sq_step;
static tysq_reset_fn sq_reset;
static tysq_finalize_fn sq_finalize;
static tysq_column_count_fn sq_col_count;
static tysq_column_type_fn sq_col_type;
static tysq_column_int64_fn sq_col_int64;
static tysq_column_double_fn sq_col_double;
static tysq_column_text_fn sq_col_text;
static tysq_column_blob_fn sq_col_blob;
static tysq_column_bytes_fn sq_col_bytes;
static tysq_column_name_fn sq_col_name;
static tysq_bind_text_fn sq_bind_text;
static tysq_bind_int64_fn sq_bind_int64;
static tysq_bind_double_fn sq_bind_double;
static tysq_bind_null_fn sq_bind_null;
static tysq_bind_count_fn sq_bind_count;
static tysq_changes_fn sq_changes;
static tysq_errmsg_fn sq_errmsg;

/* SQLITE_TRANSIENT: sqlite copies the bound text. */
#define TY_SQL_TRANSIENT ((void (*)(void *))(-1))

enum {
  TY_SQL_OK = 0,
  TY_SQL_ROW = 100,
  TY_SQL_DONE = 101,
  TY_SQL_INTEGER = 1,
  TY_SQL_FLOAT = 2,
  TY_SQL_TEXT = 3,
  TY_SQL_BLOB = 4,
  TY_SQL_NULLT = 5
};

/* ty_sql_stmt_run modes, shared with lib/69_sql.teyru. */
enum { TY_SQL_MODE_QUERY = 0, TY_SQL_MODE_UPDATE = 1, TY_SQL_MODE_AUTO = 2 };

static char ty_sql_global_err[512];
static int ty_sql_load_tried;
static int ty_sql_loaded;

/* ---- the handle registries ---------------------------------------------- */

typedef struct {
  tysq *db;
  int closed;
  char err[512];
} tysql_conn;

typedef struct {
  int64_t conn;
  tysq_stmt *stmt;
  int closed;
  char err[512];
} tysql_stmt;

typedef struct {
  int64_t stmt;
  int has_row;
  int closed;
  int was_null;
  char err[512];
} tysql_rs;

static tysql_conn *ty_sql_conns;
static int64_t ty_sql_nconn;
static tysql_stmt *ty_sql_stmts;
static int64_t ty_sql_nstmt;
static tysql_rs *ty_sql_rss;
static int64_t ty_sql_nrs;

static void ty_sql_set_err(char *dst, const char *msg) {
  snprintf(dst, 512, "%s", msg && *msg ? msg : "sqlite error");
}

static tysql_conn *ty_sql_conn_of(int64_t id) {
  if (id <= 0 || id > ty_sql_nconn) return NULL;
  return &ty_sql_conns[id - 1];
}

static tysql_stmt *ty_sql_stmt_of(int64_t id) {
  if (id <= 0 || id > ty_sql_nstmt) return NULL;
  return &ty_sql_stmts[id - 1];
}

static tysql_rs *ty_sql_rs_of(int64_t id) {
  if (id <= 0 || id > ty_sql_nrs) return NULL;
  return &ty_sql_rss[id - 1];
}

/* A connection an operation may use: sets the connection's err text and
   answers -1 when the id is unknown or the connection is closed. */
static int ty_sql_usable_conn(int64_t id, tysql_conn **out) {
  *out = NULL;
  tysql_conn *c = ty_sql_conn_of(id);
  if (!c) {
    snprintf(ty_sql_global_err, sizeof ty_sql_global_err, "invalid connection handle: %lld",
             (long long)id);
    return -1;
  }
  if (c->closed || !c->db) {
    ty_sql_set_err(c->err, "connection is closed");
    return -1;
  }
  *out = c;
  return 0;
}

static int ty_sql_usable_stmt(int64_t id, tysql_stmt **out) {
  tysql_stmt *s = ty_sql_stmt_of(id);
  if (!s) {
    snprintf(ty_sql_global_err, sizeof ty_sql_global_err, "invalid statement handle: %lld",
             (long long)id);
    return -1;
  }
  if (s->closed || !s->stmt) {
    ty_sql_set_err(s->err, "statement is closed");
    return -1;
  }
  tysql_conn *c = NULL;
  if (ty_sql_usable_conn(s->conn, &c) < 0) {
    ty_sql_set_err(s->err, c && c->err[0] ? c->err : "connection is closed");
    return -1;
  }
  *out = s;
  return 0;
}

/* ---- loading ------------------------------------------------------------- */

#if !defined(_WIN32)
static int ty_sql_symbol(void *handle, const char *name, void **slot) {
  void *p = dlsym(handle, name);
  if (!p) {
    snprintf(ty_sql_global_err, sizeof ty_sql_global_err,
             "sqlite3 library not found: libsqlite3.so.0 has no %s", name);
    return -1;
  }
  *slot = p;
  return 0;
}
#endif

/* 0 when libsqlite3 is loaded, -1 when it is not there. Tried once: the
   answer does not change during a run, and re-trying would only re-read
   dlerror. */
static int ty_sql_load(void) {
  if (ty_sql_loaded) return 0;
  if (ty_sql_load_tried) return -1;
  ty_sql_load_tried = 1;
#if defined(_WIN32)
  snprintf(ty_sql_global_err, sizeof ty_sql_global_err,
           "sqlite3 library not found: SQLite support is POSIX-only in this build "
           "(no sqlite3.dll loading)");
  return -1;
#else
  void *h = dlopen("libsqlite3.so.0", RTLD_NOW | RTLD_LOCAL);
  const char *detail = h ? NULL : dlerror();
  if (!h) {
    h = dlopen("libsqlite3.so", RTLD_NOW | RTLD_LOCAL);
    if (!h) detail = dlerror();
  }
  if (!h) {
    snprintf(ty_sql_global_err, sizeof ty_sql_global_err,
             "sqlite3 library not found: libsqlite3.so.0 (%s)",
             detail && *detail ? detail : "load failed");
    return -1;
  }
  if (ty_sql_symbol(h, "sqlite3_open", (void **)&sq_open) < 0 ||
      ty_sql_symbol(h, "sqlite3_close", (void **)&sq_close) < 0 ||
      ty_sql_symbol(h, "sqlite3_prepare_v2", (void **)&sq_prepare) < 0 ||
      ty_sql_symbol(h, "sqlite3_step", (void **)&sq_step) < 0 ||
      ty_sql_symbol(h, "sqlite3_reset", (void **)&sq_reset) < 0 ||
      ty_sql_symbol(h, "sqlite3_finalize", (void **)&sq_finalize) < 0 ||
      ty_sql_symbol(h, "sqlite3_column_count", (void **)&sq_col_count) < 0 ||
      ty_sql_symbol(h, "sqlite3_column_type", (void **)&sq_col_type) < 0 ||
      ty_sql_symbol(h, "sqlite3_column_int64", (void **)&sq_col_int64) < 0 ||
      ty_sql_symbol(h, "sqlite3_column_double", (void **)&sq_col_double) < 0 ||
      ty_sql_symbol(h, "sqlite3_column_text", (void **)&sq_col_text) < 0 ||
      ty_sql_symbol(h, "sqlite3_column_blob", (void **)&sq_col_blob) < 0 ||
      ty_sql_symbol(h, "sqlite3_column_bytes", (void **)&sq_col_bytes) < 0 ||
      ty_sql_symbol(h, "sqlite3_column_name", (void **)&sq_col_name) < 0 ||
      ty_sql_symbol(h, "sqlite3_bind_text", (void **)&sq_bind_text) < 0 ||
      ty_sql_symbol(h, "sqlite3_bind_int64", (void **)&sq_bind_int64) < 0 ||
      ty_sql_symbol(h, "sqlite3_bind_double", (void **)&sq_bind_double) < 0 ||
      ty_sql_symbol(h, "sqlite3_bind_null", (void **)&sq_bind_null) < 0 ||
      ty_sql_symbol(h, "sqlite3_bind_parameter_count", (void **)&sq_bind_count) < 0 ||
      ty_sql_symbol(h, "sqlite3_changes", (void **)&sq_changes) < 0 ||
      ty_sql_symbol(h, "sqlite3_errmsg", (void **)&sq_errmsg) < 0) {
    return -1;
  }
  ty_sql_loaded = 1;
  return 0;
#endif
}

/* The bytes of a Teyru string as a C string, or NULL (same rule as
   tyrt_proc.c: a NUL inside would name something else if truncated). */
static const char *ty_sql_cstr(tystr *s) {
  if (!s) return NULL;
  if ((int64_t)strlen(TY_STR_DATA(s)) != s->blen) return NULL;
  return TY_STR_DATA(s);
}

static int ty_sql_out_id(tyarr *out, int64_t id) {
  if (!out || out->esize != 8 || out->len < 1) return -1;
  ((int64_t *)out->data)[0] = id;
  return 0;
}

/* Run one no-result statement (BEGIN, COMMIT, ROLLBACK) on a connection. */
static int ty_sql_run_simple(tysq *db, const char *sql, char *err) {
  tysq_stmt *st = NULL;
  if (sq_prepare(db, sql, -1, &st, NULL) != TY_SQL_OK) {
    ty_sql_set_err(err, sq_errmsg(db));
    if (st) sq_finalize(st);
    return -1;
  }
  int rc = sq_step(st);
  sq_finalize(st);
  if (rc != TY_SQL_DONE && rc != TY_SQL_ROW) {
    ty_sql_set_err(err, sq_errmsg(db));
    return -1;
  }
  return 0;
}

/* ---- connections --------------------------------------------------------- */

/* out[0] receives the connection id. -1 with the global text set when the
   library is missing or the database cannot be opened. */
int32_t ty_sql_open(tystr *path, tyarr *out) {
  if (ty_sql_load() < 0) return -1;
  const char *p = ty_sql_cstr(path);
  if (!p) {
    snprintf(ty_sql_global_err, sizeof ty_sql_global_err, "database path contains a NUL byte");
    return -1;
  }
  tysq *db = NULL;
  int rc = sq_open(p, &db);
  if (rc != TY_SQL_OK || !db) {
    snprintf(ty_sql_global_err, sizeof ty_sql_global_err, "cannot open database %s: %s", p,
             db ? sq_errmsg(db) : "out of memory");
    if (db) sq_close(db);
    return -1;
  }
  tysql_conn *nc = (tysql_conn *)realloc(ty_sql_conns, (size_t)(ty_sql_nconn + 1) * sizeof *nc);
  if (!nc) {
    snprintf(ty_sql_global_err, sizeof ty_sql_global_err, "out of memory");
    sq_close(db);
    return -1;
  }
  ty_sql_conns = nc;
  tysql_conn *c = &ty_sql_conns[ty_sql_nconn++];
  memset(c, 0, sizeof *c);
  c->db = db;
  if (ty_sql_out_id(out, ty_sql_nconn) < 0) return -1;
  return 0;
}

/* Closing finalizes the connection's statements first: sqlite3_close
   refuses (SQLITE_BUSY) while any statement is unfinalized. Idempotent. */
int32_t ty_sql_close_conn(int64_t id) {
  tysql_conn *c = ty_sql_conn_of(id);
  if (!c) return -1;
  if (c->closed) return 0;
  for (int64_t i = 0; i < ty_sql_nstmt; i++) {
    if (ty_sql_stmts[i].conn == id && ty_sql_stmts[i].stmt) {
      sq_finalize(ty_sql_stmts[i].stmt);
      ty_sql_stmts[i].stmt = NULL;
      ty_sql_stmts[i].closed = 1;
    }
  }
  c->closed = 1;
  if (c->db) {
    sq_close(c->db);
    c->db = NULL;
  }
  return 0;
}

/* BEGIN / COMMIT / ROLLBACK pass-through for auto-commit control. */
int32_t ty_sql_exec_conn(int64_t id, tystr *sql) {
  tysql_conn *c;
  if (ty_sql_usable_conn(id, &c) < 0) return -1;
  const char *s = ty_sql_cstr(sql);
  if (!s) {
    ty_sql_set_err(c->err, "sql contains a NUL byte");
    return -1;
  }
  return ty_sql_run_simple(c->db, s, c->err);
}

/* ---- statements ---------------------------------------------------------- */

/* out[0] receives the statement id. The prepared statement stays open and
   reusable; only a step error or an explicit close ends it. */
int32_t ty_sql_prepare_stmt(int64_t conn_id, tystr *sql, tyarr *out) {
  tysql_conn *c;
  if (ty_sql_usable_conn(conn_id, &c) < 0) return -1;
  const char *s = ty_sql_cstr(sql);
  if (!s) {
    ty_sql_set_err(c->err, "sql contains a NUL byte");
    return -1;
  }
  tysq_stmt *st = NULL;
  int rc = sq_prepare(c->db, s, -1, &st, NULL);
  if (rc != TY_SQL_OK) {
    ty_sql_set_err(c->err, sq_errmsg(c->db));
    if (st) sq_finalize(st);
    return -1;
  }
  tysql_stmt *ns =
      (tysql_stmt *)realloc(ty_sql_stmts, (size_t)(ty_sql_nstmt + 1) * sizeof *ns);
  if (!ns) {
    ty_sql_set_err(c->err, "out of memory");
    sq_finalize(st);
    return -1;
  }
  ty_sql_stmts = ns;
  tysql_stmt *stmt = &ty_sql_stmts[ty_sql_nstmt++];
  memset(stmt, 0, sizeof *stmt);
  stmt->conn = conn_id;
  stmt->stmt = st;
  if (ty_sql_out_id(out, ty_sql_nstmt) < 0) return -1;
  return 0;
}

/* Invalidate result sets left over from an earlier run of this statement:
   their row is gone the moment the statement is reset. */
static void ty_sql_invalidate_rs(int64_t stmt_id) {
  for (int64_t i = 0; i < ty_sql_nrs; i++) {
    if (ty_sql_rss[i].stmt == stmt_id) {
      ty_sql_rss[i].has_row = 0;
      ty_sql_rss[i].closed = 1;
    }
  }
}

/* One execution of a prepared statement.
 *
 * mode QUERY: answers 1 with out[0] a result-set id positioned before the
 *   first row, so the caller's first next() lands on it, exactly as JDBC's
 *   cursor starts. Stepping errors (a constraint the SELECT itself trips)
 *   therefore surface at that next(), not here; prepare-time errors such as
 *   a missing table already surfaced while preparing.
 * mode UPDATE: steps to completion; answers 0 with out[0] the change count.
 * mode AUTO: QUERY when the statement produces columns, UPDATE otherwise.
 * -1 on error, with the statement's err text set; a step error also carries
 * sqlite's errmsg, copied before anything can overwrite it. */
int32_t ty_sql_stmt_run(int64_t stmt_id, int32_t mode, tyarr *out) {
  tysql_stmt *s;
  if (ty_sql_usable_stmt(stmt_id, &s) < 0) return -1;
  tysql_conn *c = ty_sql_conn_of(s->conn);
  ty_sql_invalidate_rs(stmt_id);
  sq_reset(s->stmt);
  int want_query = mode == TY_SQL_MODE_QUERY ||
                   (mode == TY_SQL_MODE_AUTO && sq_col_count(s->stmt) > 0);
  if (!want_query) {
    int rc;
    do {
      rc = sq_step(s->stmt);
    } while (rc == TY_SQL_ROW);
    if (rc != TY_SQL_DONE) {
      ty_sql_set_err(s->err, sq_errmsg(c->db));
      return -1;
    }
    return ty_sql_out_id(out, sq_changes(c->db)) < 0 ? -1 : 0;
  }
  tysql_rs *nr = (tysql_rs *)realloc(ty_sql_rss, (size_t)(ty_sql_nrs + 1) * sizeof *nr);
  if (!nr) {
    ty_sql_set_err(s->err, "out of memory");
    return -1;
  }
  ty_sql_rss = nr;
  tysql_rs *rs = &ty_sql_rss[ty_sql_nrs++];
  memset(rs, 0, sizeof *rs);
  rs->stmt = stmt_id;
  rs->has_row = 0;
  return ty_sql_out_id(out, ty_sql_nrs) < 0 ? -1 : 1;
}

int32_t ty_sql_stmt_close(int64_t stmt_id) {
  tysql_stmt *s = ty_sql_stmt_of(stmt_id);
  if (!s) return -1;
  if (s->closed) return 0;
  ty_sql_invalidate_rs(stmt_id);
  if (s->stmt) {
    sq_finalize(s->stmt);
    s->stmt = NULL;
  }
  s->closed = 1;
  return 0;
}

/* ---- binding ------------------------------------------------------------- */

static int ty_sql_bind_check(tysql_stmt *s, int32_t idx) {
  int n = sq_bind_count(s->stmt);
  if (idx < 1 || idx > n) {
    snprintf(s->err, sizeof s->err, "parameter index out of range: %d (statement has %d)",
             (int)idx, n);
    return -1;
  }
  /* Re-binding a statement that has run needs a reset first: sqlite answers
     SQLITE_MISUSE ("bad parameter or other API misuse") for a bind landed
     on a stepped-out statement. Resetting a fresh statement is a no-op, and
     it keeps the previous bindings, so re-setting one parameter of four
     still works -- the PreparedStatement reuse the Teyru side promises. */
  sq_reset(s->stmt);
  return 0;
}

int32_t ty_sql_bind_text(int64_t stmt_id, int32_t idx, tystr *v) {
  tysql_stmt *s;
  if (ty_sql_usable_stmt(stmt_id, &s) < 0) return -1;
  if (ty_sql_bind_check(s, idx) < 0) return -1;
  tysql_conn *c = ty_sql_conn_of(s->conn);
  const char *t = ty_sql_cstr(v);
  int rc;
  if (!v) {
    rc = sq_bind_null(s->stmt, idx);
  } else if (!t) {
    ty_sql_set_err(s->err, "string contains a NUL byte");
    return -1;
  } else {
    rc = sq_bind_text(s->stmt, idx, t, (int)v->blen, TY_SQL_TRANSIENT);
  }
  if (rc != TY_SQL_OK) {
    ty_sql_set_err(s->err, sq_errmsg(c->db));
    return -1;
  }
  return 0;
}

int32_t ty_sql_bind_long(int64_t stmt_id, int32_t idx, int64_t v) {
  tysql_stmt *s;
  if (ty_sql_usable_stmt(stmt_id, &s) < 0) return -1;
  if (ty_sql_bind_check(s, idx) < 0) return -1;
  tysql_conn *c = ty_sql_conn_of(s->conn);
  if (sq_bind_int64(s->stmt, idx, v) != TY_SQL_OK) {
    ty_sql_set_err(s->err, sq_errmsg(c->db));
    return -1;
  }
  return 0;
}

int32_t ty_sql_bind_double(int64_t stmt_id, int32_t idx, double v) {
  tysql_stmt *s;
  if (ty_sql_usable_stmt(stmt_id, &s) < 0) return -1;
  if (ty_sql_bind_check(s, idx) < 0) return -1;
  tysql_conn *c = ty_sql_conn_of(s->conn);
  if (sq_bind_double(s->stmt, idx, v) != TY_SQL_OK) {
    ty_sql_set_err(s->err, sq_errmsg(c->db));
    return -1;
  }
  return 0;
}

int32_t ty_sql_bind_null(int64_t stmt_id, int32_t idx) {
  tysql_stmt *s;
  if (ty_sql_usable_stmt(stmt_id, &s) < 0) return -1;
  if (ty_sql_bind_check(s, idx) < 0) return -1;
  tysql_conn *c = ty_sql_conn_of(s->conn);
  if (sq_bind_null(s->stmt, idx) != TY_SQL_OK) {
    ty_sql_set_err(s->err, sq_errmsg(c->db));
    return -1;
  }
  return 0;
}

/* The boxed layouts tyrt.c's DEFBOX writes: the class word, then the value. */
typedef struct {
  tyobj obj;
  int32_t v;
} tysql_box32;
typedef struct {
  tyobj obj;
  int64_t v;
} tysql_box64;
typedef struct {
  tyobj obj;
  double v;
} tysql_boxd;

/* setObject by the boxed type: null, String, Integer, Long, Double, Float,
   Boolean, Byte, Short and Character bind as their values, and anything
   else is refused by name rather than stringified into the database. */
int32_t ty_sql_bind_object(int64_t stmt_id, int32_t idx, void *o) {
  tysql_stmt *s;
  if (ty_sql_usable_stmt(stmt_id, &s) < 0) return -1;
  if (ty_sql_bind_check(s, idx) < 0) return -1;
  tysql_conn *c = ty_sql_conn_of(s->conn);
  int rc = TY_SQL_OK;
  if (!o) {
    rc = sq_bind_null(s->stmt, idx);
  } else if (((tyobj *)o)->cls == TY_STRING) {
    tystr *t = (tystr *)o;
    const char *bytes = ty_sql_cstr(t);
    if (!bytes) {
      ty_sql_set_err(s->err, "string contains a NUL byte");
      return -1;
    }
    rc = sq_bind_text(s->stmt, idx, bytes, (int)t->blen, TY_SQL_TRANSIENT);
  } else if (((tyobj *)o)->cls == TY_BOX[5]) {
    rc = sq_bind_int64(s->stmt, idx, ((tysql_box32 *)o)->v);
  } else if (((tyobj *)o)->cls == TY_BOX[6]) {
    rc = sq_bind_int64(s->stmt, idx, ((tysql_box64 *)o)->v);
  } else if (((tyobj *)o)->cls == TY_BOX[8]) {
    rc = sq_bind_double(s->stmt, idx, ((tysql_boxd *)o)->v);
  } else if (((tyobj *)o)->cls == TY_BOX[7]) {
    rc = sq_bind_double(s->stmt, idx, (double)((float)((tysql_boxd *)o)->v));
  } else if (((tyobj *)o)->cls == TY_BOX[1] || ((tyobj *)o)->cls == TY_BOX[2] ||
             ((tyobj *)o)->cls == TY_BOX[3] || ((tyobj *)o)->cls == TY_BOX[4]) {
    rc = sq_bind_int64(s->stmt, idx, ((tysql_box32 *)o)->v);
  } else {
    const char *jn = ((tyobj *)o)->cls ? ((tyobj *)o)->cls->jname : NULL;
    snprintf(s->err, sizeof s->err, "unsupported type for setObject: %s", jn ? jn : "?");
    return -1;
  }
  if (rc != TY_SQL_OK) {
    ty_sql_set_err(s->err, sq_errmsg(c->db));
    return -1;
  }
  return 0;
}

/* ---- result sets --------------------------------------------------------- */

/* 1 when a row is now current, 0 at the end, -1 on error. */
int32_t ty_sql_rs_next(int64_t rs_id) {
  tysql_rs *rs = ty_sql_rs_of(rs_id);
  if (!rs) {
    snprintf(ty_sql_global_err, sizeof ty_sql_global_err, "invalid result set handle: %lld",
             (long long)rs_id);
    return -1;
  }
  if (rs->closed) {
    ty_sql_set_err(rs->err, "result set is closed");
    return -1;
  }
  tysql_stmt *s;
  if (ty_sql_usable_stmt(rs->stmt, &s) < 0) {
    ty_sql_set_err(rs->err, s ? s->err : "statement is closed");
    return -1;
  }
  tysql_conn *c = ty_sql_conn_of(s->conn);
  int rc = sq_step(s->stmt);
  if (rc == TY_SQL_ROW) {
    rs->has_row = 1;
    return 1;
  }
  if (rc == TY_SQL_DONE) {
    rs->has_row = 0;
    return 0;
  }
  rs->has_row = 0;
  ty_sql_set_err(rs->err, sq_errmsg(c->db));
  return -1;
}

/* The Teyru side calls this before every getter: a getter that answered 0
   or null for "no row" would be indistinguishable from a SQL NULL. */
int32_t ty_sql_rs_check_row(int64_t rs_id) {
  tysql_rs *rs = ty_sql_rs_of(rs_id);
  if (!rs) {
    snprintf(ty_sql_global_err, sizeof ty_sql_global_err, "invalid result set handle: %lld",
             (long long)rs_id);
    return -1;
  }
  if (rs->closed) {
    ty_sql_set_err(rs->err, "result set is closed");
    return -1;
  }
  if (!rs->has_row) {
    ty_sql_set_err(rs->err, "no current row");
    return -1;
  }
  return 0;
}

static int ty_sql_ascii_ieq(const char *a, const char *b) {
  for (;; a++, b++) {
    char ca = *a, cb = *b;
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return 0;
    if (!ca) return 1;
  }
}

/* Label lookup is case-insensitive, as JDBC requires, over the column names
   sqlite reports. out[0] receives the 1-based column index. */
int32_t ty_sql_rs_col_index(int64_t rs_id, tystr *label, tyarr *out) {
  tysql_rs *rs = ty_sql_rs_of(rs_id);
  if (!rs) return -1;
  tysql_stmt *s;
  if (ty_sql_usable_stmt(rs->stmt, &s) < 0) {
    ty_sql_set_err(rs->err, "statement is closed");
    return -1;
  }
  const char *want = ty_sql_cstr(label);
  if (!want) {
    ty_sql_set_err(rs->err, "column label contains a NUL byte");
    return -1;
  }
  int n = sq_col_count(s->stmt);
  for (int i = 0; i < n; i++) {
    const char *name = sq_col_name(s->stmt, i);
    if (name && ty_sql_ascii_ieq(name, want)) {
      return ty_sql_out_id(out, i + 1) < 0 ? -1 : 0;
    }
  }
  snprintf(rs->err, sizeof rs->err, "no column named %s", want);
  return -1;
}

int32_t ty_sql_rs_check_col(int64_t rs_id, int32_t col) {
  tysql_rs *rs = ty_sql_rs_of(rs_id);
  if (!rs) return -1;
  tysql_stmt *s;
  if (ty_sql_usable_stmt(rs->stmt, &s) < 0) {
    ty_sql_set_err(rs->err, "statement is closed");
    return -1;
  }
  int n = sq_col_count(s->stmt);
  if (col < 1 || col > n) {
    snprintf(rs->err, sizeof rs->err, "column index out of range: %d (row has %d)", (int)col, n);
    return -1;
  }
  return 0;
}

/* The statement behind a checked result set, or NULL. The Teyru side checks
   the row and column before every getter, so the getters may assume both;
   they still answer a neutral value rather than dereferencing a dead
   statement if that assumption is ever broken. */
static tysql_stmt *ty_sql_rs_stmt(tysql_rs *rs) {
  if (!rs || rs->closed || !rs->has_row) return NULL;
  tysql_stmt *s = ty_sql_stmt_of(rs->stmt);
  if (!s || s->closed || !s->stmt) return NULL;
  return s;
}

tystr *ty_sql_rs_get_string(int64_t rs_id, int32_t col) {
  tysql_rs *rs = ty_sql_rs_of(rs_id);
  tysql_stmt *s = ty_sql_rs_stmt(rs);
  if (!s) return NULL;
  if (sq_col_type(s->stmt, col - 1) == TY_SQL_NULLT) {
    rs->was_null = 1;
    return NULL;
  }
  rs->was_null = 0;
  const unsigned char *t = sq_col_text(s->stmt, col - 1);
  int n = sq_col_bytes(s->stmt, col - 1);
  if (!t) return ty_str_new("", 0);
  return ty_str_new((const char *)t, n);
}

int64_t ty_sql_rs_get_long(int64_t rs_id, int32_t col) {
  tysql_rs *rs = ty_sql_rs_of(rs_id);
  tysql_stmt *s = ty_sql_rs_stmt(rs);
  if (!s) return 0;
  if (sq_col_type(s->stmt, col - 1) == TY_SQL_NULLT) {
    rs->was_null = 1;
    return 0;
  }
  rs->was_null = 0;
  return sq_col_int64(s->stmt, col - 1);
}

double ty_sql_rs_get_double(int64_t rs_id, int32_t col) {
  tysql_rs *rs = ty_sql_rs_of(rs_id);
  tysql_stmt *s = ty_sql_rs_stmt(rs);
  if (!s) return 0;
  if (sq_col_type(s->stmt, col - 1) == TY_SQL_NULLT) {
    rs->was_null = 1;
    return 0;
  }
  rs->was_null = 0;
  return sq_col_double(s->stmt, col - 1);
}

/* INTEGER answers Integer when it fits, Long when it does not (the sqlite
   JDBC driver's choice), REAL a Double, TEXT a String, BLOB a byte[], and
   NULL null. */
void *ty_sql_rs_get_object(int64_t rs_id, int32_t col) {
  tysql_rs *rs = ty_sql_rs_of(rs_id);
  tysql_stmt *s = ty_sql_rs_stmt(rs);
  if (!s) return NULL;
  int type = sq_col_type(s->stmt, col - 1);
  if (type == TY_SQL_NULLT) {
    rs->was_null = 1;
    return NULL;
  }
  rs->was_null = 0;
  switch (type) {
    case TY_SQL_INTEGER: {
      int64_t v = sq_col_int64(s->stmt, col - 1);
      if (v >= INT32_MIN && v <= INT32_MAX) return ty_box_int((int32_t)v);
      return ty_box_long(v);
    }
    case TY_SQL_FLOAT:
      return ty_box_double(sq_col_double(s->stmt, col - 1));
    case TY_SQL_BLOB: {
      const void *b = sq_col_blob(s->stmt, col - 1);
      int n = sq_col_bytes(s->stmt, col - 1);
      tyarr *a = ty_alloc_arr(n > 0 ? n : 0, 1);
      if (a && n > 0 && b) memcpy(a->data, b, (size_t)n);
      return a;
    }
    default: {
      const unsigned char *t = sq_col_text(s->stmt, col - 1);
      int n = sq_col_bytes(s->stmt, col - 1);
      if (!t) return ty_str_new("", 0);
      return ty_str_new((const char *)t, n);
    }
  }
}

int32_t ty_sql_rs_was_null(int64_t rs_id) {
  tysql_rs *rs = ty_sql_rs_of(rs_id);
  return rs ? rs->was_null : 0;
}

int32_t ty_sql_rs_close(int64_t rs_id) {
  tysql_rs *rs = ty_sql_rs_of(rs_id);
  if (!rs) return -1;
  rs->closed = 1;
  rs->has_row = 0;
  return 0;
}

/* ---- error text ---------------------------------------------------------- */

/* kind: 0 the global load/open text, 1 a connection, 2 a statement, 3 a
   result set. */
tystr *ty_sql_err(int32_t kind, int64_t id) {
  const char *msg = ty_sql_global_err;
  if (kind == 1) {
    tysql_conn *c = ty_sql_conn_of(id);
    msg = c && c->err[0] ? c->err : ty_sql_global_err;
  } else if (kind == 2) {
    tysql_stmt *s = ty_sql_stmt_of(id);
    msg = s && s->err[0] ? s->err : ty_sql_global_err;
  } else if (kind == 3) {
    tysql_rs *rs = ty_sql_rs_of(id);
    msg = rs && rs->err[0] ? rs->err : ty_sql_global_err;
  }
  if (!msg || !*msg) msg = "sqlite error";
  return ty_str_new(msg, (int64_t)strlen(msg));
}

tystr *ty_sql_last_err(void) {
  const char *msg = ty_sql_global_err[0] ? ty_sql_global_err : "sqlite error";
  return ty_str_new(msg, (int64_t)strlen(msg));
}
