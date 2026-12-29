#include "engine.h"
#include "read_cache.h"
#include "laplace/os.h"
#include "libpq-events.h"
#include <limits.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    LP_OID_BYTEA  = 17,
    LP_OID_INT8   = 20,
    LP_OID_INT2   = 21,
    LP_OID_INT4   = 23,
    LP_OID_TEXT   = 25,
    LP_OID_OID    = 26,
    LP_OID_FLOAT8 = 701
};

typedef struct {
    const char *name;
    int arity;
    const char *sql;
} SqlMeta;

static const SqlMeta SQL_META[LP_SQL_COUNT] = {
#define LP_SQL(name, arity, sql) { #name, arity, sql },
#include "sql_catalog.def"
#undef LP_SQL
};

typedef struct {
    int ready;
    char *expanded;
} ContractPlan;

#define LP_READ_OP_CACHE_MAX 64

typedef struct {
    char *sig;
    int has_limit;
    int ready;
    char stmt_name[16];
} ReadOpPlan;

typedef struct {
    PGconn *pg;
    int has_binding;
    DbBinding binding;
    DbReadCounts reads;
    char *turn_error;
    size_t turn_capacity;
    DbCancelled cancelled;
    void *cancel_context;
    double deadline;
    bool request_cancelled;
    ContractPlan plans[LP_SQL_COUNT];
    ReadOpPlan read_ops[LP_READ_OP_CACHE_MAX];
    int n_read_ops;
} ContractConn;

typedef struct {
    PGconn *pg;
    ContractConn *state;
} ContractEntry;

static pthread_mutex_t contract_mu = PTHREAD_MUTEX_INITIALIZER;
static ContractEntry *contract_conns;
static size_t contract_n, contract_cap;

const char *lp_sql_name(LpSqlId id) {
    return (id >= 0 && id < LP_SQL_COUNT) ? SQL_META[id].name : "INVALID";
}

int lp_sql_arity(LpSqlId id) {
    return (id >= 0 && id < LP_SQL_COUNT) ? SQL_META[id].arity : -1;
}

const char *lp_sql_template(LpSqlId id) {
    return (id >= 0 && id < LP_SQL_COUNT) ? SQL_META[id].sql : "";
}

static void put_be16(lp_buf *b, uint16_t v) {
    uint8_t p[2] = { (uint8_t)(v >> 8), (uint8_t)v };
    lp_buf_put(b, p, sizeof p);
}

static void put_be32(lp_buf *b, uint32_t v) {
    uint8_t p[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    lp_buf_put(b, p, sizeof p);
}

static void put_be64(lp_buf *b, uint64_t v) {
    uint8_t p[8] = {
        (uint8_t)(v >> 56), (uint8_t)(v >> 48), (uint8_t)(v >> 40), (uint8_t)(v >> 32),
        (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8),  (uint8_t)v
    };
    lp_buf_put(b, p, sizeof p);
}

/* Binds are needed only after the arity check. Derive their stack width
 * from the widest compiled SQL contract, including new declarations. */
typedef union {
#define LP_SQL(name, arity, sql) char slot_##name[(arity) ? (arity) : 1];
#include "sql_catalog.def"
#undef LP_SQL
} BindWidth;

static void pg_array_head(lp_buf *b, uint32_t elem_oid, size_t n) {
    put_be32(b, n ? 1u : 0u);
    put_be32(b, 0u);
    put_be32(b, elem_oid);
    if (n) {
        put_be32(b, (uint32_t)n);
        put_be32(b, 1u);
    }
}

void arg_null(Args *a) {
    (void)arg_slot(a, SQL_NULL);
}

void arg_bool(Args *a, bool v) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    uint8_t byte = v ? 1u : 0u;
    lp_buf_put(&s->b, &byte, 1);
}

void arg_i16(Args *a, int16_t v) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    put_be16(&s->b, (uint16_t)v);
}

void arg_i32(Args *a, int32_t v) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    put_be32(&s->b, (uint32_t)v);
}

void arg_i64(Args *a, int64_t v) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    put_be64(&s->b, (uint64_t)v);
}

void arg_f64_bin(Args *a, double v) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    uint64_t u;
    memcpy(&u, &v, sizeof u);
    put_be64(&s->b, u);
}

void arg_f64_array(Args *a, const double *vals, size_t n) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    pg_array_head(&s->b, LP_OID_FLOAT8, n);
    for (size_t i = 0; i < n; i++) {
        uint64_t u;
        memcpy(&u, &vals[i], sizeof u);
        put_be32(&s->b, 8u);
        put_be64(&s->b, u);
    }
}

void arg_oid(Args *a, uint32_t oid) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    put_be32(&s->b, oid);
}

void arg_id(Args *a, const lp_id *id) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    lp_buf_put(&s->b, id->b, sizeof id->b);
}

void arg_take_binary(Args *a, lp_buf *payload) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    s->b = *payload;
    *payload = (lp_buf){0};
}

void arg_text_bin(Args *a, const char *str, size_t len) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    if (len) lp_buf_put(&s->b, str, len);
    else lp_buf_put(&s->b, "", 0);
}

void arg_bytea_array(Args *a, const uint8_t *const *items, const size_t *lens, size_t n) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    pg_array_head(&s->b, LP_OID_BYTEA, n);
    for (size_t i = 0; i < n; i++) {
        put_be32(&s->b, (uint32_t)lens[i]);
        if (lens[i]) lp_buf_put(&s->b, items[i], lens[i]);
    }
}

void arg_i16_array(Args *a, const int16_t *vals, size_t n) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    pg_array_head(&s->b, LP_OID_INT2, n);
    for (size_t i = 0; i < n; i++) {
        put_be32(&s->b, 2u);
        put_be16(&s->b, (uint16_t)vals[i]);
    }
}

void arg_i32_array(Args *a, const int32_t *vals, size_t n) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    pg_array_head(&s->b, LP_OID_INT4, n);
    for (size_t i = 0; i < n; i++) {
        put_be32(&s->b, 4u);
        put_be32(&s->b, (uint32_t)vals[i]);
    }
}

void arg_i64_array(Args *a, const int64_t *vals, size_t n) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    pg_array_head(&s->b, LP_OID_INT8, n);
    for (size_t i = 0; i < n; i++) {
        put_be32(&s->b, 8u);
        put_be64(&s->b, (uint64_t)vals[i]);
    }
}

void arg_oid_array(Args *a, const uint32_t *vals, size_t n) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    pg_array_head(&s->b, LP_OID_OID, n);
    for (size_t i = 0; i < n; i++) {
        put_be32(&s->b, 4u);
        put_be32(&s->b, vals[i]);
    }
}

void arg_text_array(Args *a, const char *const *items, size_t n) {
    SqlArg *s = arg_slot(a, SQL_BIN);
    pg_array_head(&s->b, LP_OID_TEXT, n);
    for (size_t i = 0; i < n; i++) {
        if (!items[i]) {
            put_be32(&s->b, 0xffffffffu);
        } else {
            size_t len = strlen(items[i]);
            put_be32(&s->b, (uint32_t)len);
            if (len) lp_buf_put(&s->b, items[i], len);
        }
    }
}

static void conn_clear_locked(ContractConn *s) {
    for (int i = 0; i < LP_SQL_COUNT; i++) {
        s->plans[i].ready = 0;
        free(s->plans[i].expanded);
        s->plans[i].expanded = NULL;
    }
    for (int i = 0; i < s->n_read_ops; i++) {
        free(s->read_ops[i].sig);
        s->read_ops[i].sig = NULL;
        s->read_ops[i].ready = 0;
    }
    s->n_read_ops = 0;
    if (s->binding.native_schema) PQfreemem((void *)s->binding.native_schema);
    if (s->binding.postgis_schema) PQfreemem((void *)s->binding.postgis_schema);
    s->binding = (DbBinding){ 0 };
    s->has_binding = 0;
}

static int contract_event_proc(PGEventId id, void *info, void *pass) {
    ContractConn *s = pass;
    if (!s) return 1;
    if (id == PGEVT_CONNRESET) {
        (void)info;
        pthread_mutex_lock(&contract_mu);
        conn_clear_locked(s);
        pthread_mutex_unlock(&contract_mu);
    } else if (id == PGEVT_CONNDESTROY) {
        pthread_mutex_lock(&contract_mu);
        for (size_t i = 0; i < contract_n; i++) {
            if (contract_conns[i].pg == s->pg) {
                contract_conns[i] = contract_conns[--contract_n];
                break;
            }
        }
        conn_clear_locked(s);
        free(s);
        pthread_mutex_unlock(&contract_mu);
    }
    return 1;
}

static ContractConn *contract_conn(PGconn *pg) {
    pthread_mutex_lock(&contract_mu);
    for (size_t i = 0; i < contract_n; i++) {
        if (contract_conns[i].pg == pg) {
            ContractConn *st = contract_conns[i].state;
            pthread_mutex_unlock(&contract_mu);
            return st;
        }
    }
    ContractConn *st = calloc(1, sizeof *st);
    if (!st) {
        pthread_mutex_unlock(&contract_mu);
        perror("contract connection");
        abort();
    }
    st->pg = pg;
    if (!PQregisterEventProc(pg, contract_event_proc, "laplace_contract", st)) {
        free(st);
        pthread_mutex_unlock(&contract_mu);
        fputs("postgres contract: cannot register libpq event proc\n", stderr);
        abort();
    }
    if (contract_n == contract_cap) {
        contract_cap = contract_cap ? contract_cap * 2 : 16;
        ContractEntry *grown = realloc(contract_conns, contract_cap * sizeof *grown);
        if (!grown) {
            pthread_mutex_unlock(&contract_mu);
            perror("contract registry");
            abort();
        }
        contract_conns = grown;
    }
    contract_conns[contract_n++] = (ContractEntry){ pg, st };
    pthread_mutex_unlock(&contract_mu);
    return st;
}

static void copy_err(char *err, size_t errsz, const char *msg) {
    if (err && errsz) {
        snprintf(err, errsz, "%s", msg && *msg ? msg : "unknown PostgreSQL error");
    }
}

static int needs_extension_binding(const char *sql) {
    return strstr(sql, "@extschema@") != NULL || strstr(sql, "@postgis@") != NULL;
}

static int has_sql_keyword(const char *s, const char *kw) {
    size_t klen = strlen(kw);
    for (size_t i = 0; i < klen; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 'a' + 'A');
        if (c != (unsigned char)kw[i]) return 0;
    }
    unsigned char next = (unsigned char)s[klen];
    return next == '\0' || next == ' ' || next == '\t' || next == '\n' || next == '\r' || next == '(';
}

/* Zero-arity utility commands (BEGIN, COMMIT, ROLLBACK, SET, SHOW, ANALYZE)
 * must not go through PQprepare, and ROLLBACK must use simple query execution
 * so PQTRANS_INERROR aborted transactions exit cleanly. */
static int is_utility_sql(const char *s) {
    if (!s) return 1;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (has_sql_keyword(s, "SELECT") || has_sql_keyword(s, "WITH") ||
        has_sql_keyword(s, "INSERT") || has_sql_keyword(s, "UPDATE") ||
        has_sql_keyword(s, "DELETE")) {
        return 0;
    }
    return 1;
}

const DbBinding *db_contract_binding(PGconn *pg, char *err, size_t errsz) {
    ContractConn *st = contract_conn(pg);
    if (st->has_binding) return &st->binding;

    PGresult *r = PQexecParams(pg, SQL_META[LP_SQL_EXT_BINDING].sql, 0, NULL, NULL, NULL, NULL, 1);
    if (PQresultStatus(r) != PGRES_TUPLES_OK || PQntuples(r) != 1) {
        copy_err(err, errsz, r ? PQerrorMessage(pg) : "extension binding failed");
        PQclear(r);
        return NULL;
    }
    st->binding.native_schema = PQescapeIdentifier(pg, PQgetvalue(r, 0, 0), (size_t)PQgetlength(r, 0, 0));
    st->binding.postgis_schema = PQescapeIdentifier(pg, PQgetvalue(r, 0, 1), (size_t)PQgetlength(r, 0, 1));
    st->binding.id_type = col_oid(r, 0, 2);
    st->binding.id_array = col_oid(r, 0, 3);
    PQclear(r);
    if (!st->binding.native_schema || !st->binding.postgis_schema || !st->binding.id_type) {
        if (st->binding.native_schema) PQfreemem((void *)st->binding.native_schema);
        if (st->binding.postgis_schema) PQfreemem((void *)st->binding.postgis_schema);
        st->binding = (DbBinding){ 0 };
        copy_err(err, errsz, "invalid installed Laplace/PostGIS extension catalog");
        return NULL;
    }
    st->has_binding = 1;
    return &st->binding;
}

static char *expand_sql(const char *sql, const DbBinding *b) {
    lp_buf out = { 0 };
    bool literal = false;
    while (*sql) {
        const char *rep = NULL;
        size_t tok = 0;
        if (b && !strncmp(sql, "@extschema@", 11)) {
            rep = b->native_schema;
            tok = 11;
        } else if (b && !strncmp(sql, "@postgis@", 9)) {
            rep = b->postgis_schema;
            tok = 9;
        }
        if (rep) {
            for (const char *p = rep; *p; p++) {
                lp_buf_put(&out, p, 1);
                if (literal && *p == '\'') lp_buf_put(&out, p, 1);
            }
            sql += tok;
        } else {
            if (*sql == '\'') {
                if (literal && sql[1] == '\'') {
                    lp_buf_put(&out, sql, 2);
                    sql += 2;
                    continue;
                }
                literal = !literal;
            }
            lp_buf_put(&out, sql++, 1);
        }
    }
    lp_buf_put(&out, "", 1);
    return (char *)out.b;
}

static int prepare_contract_stmt(PGconn *pg, ContractConn *st, LpSqlId id, char *stmt_name, size_t nsz, char *err, size_t errsz) {
    if (id < 0 || id >= LP_SQL_COUNT) {
        copy_err(err, errsz, "invalid SQL catalog identifier");
        return -1;
    }
    snprintf(stmt_name, nsz, "lp_c%03d", (int)id);
    ContractPlan *plan = &st->plans[id];
    if (plan->ready) return 0;

    const char *tmpl = SQL_META[id].sql;
    if (!plan->expanded) {
        const DbBinding *b = NULL;
        if (needs_extension_binding(tmpl)) {
            b = db_contract_binding(pg, err, errsz);
            if (!b) return -1;
        }
        plan->expanded = expand_sql(tmpl, b);
    }
    PGresult *p = PQprepare(pg, stmt_name, plan->expanded, SQL_META[id].arity, NULL);
    if (!p || PQresultStatus(p) != PGRES_COMMAND_OK) {
        copy_err(err, errsz, PQerrorMessage(pg));
        PQclear(p);
        return -1;
    }
    PQclear(p);
    plan->ready = 1;
    return 0;
}

void db_contract_turn_guard(PGconn *pg,char *error,size_t capacity){
    ContractConn *st=contract_conn(pg);
    st->reads.failed=0;
    st->turn_error=error;st->turn_capacity=capacity;
    if(error && capacity)error[0]=0;
}
const DbReadCounts *db_read_counts(PGconn *pg){
    return pg ? &contract_conn(pg)->reads : NULL;
}
static void count_data_result(ContractConn *st,PGresult *result){
    if (result && PQresultStatus(result)==PGRES_TUPLES_OK) {
        st->reads.probes++;
        st->reads.rows+=(uint64_t)PQntuples(result);
    }
}
/* The lease remains exclusive until cancellation and the final ReadyForQuery.
 * A later request must never inherit either a result or an outstanding cancel. */
void db_contract_cancel_hook(PGconn *pg, DbCancelled cancelled, void *context) {
    ContractConn *st = contract_conn(pg);
    st->cancelled = cancelled;
    st->cancel_context = context;
    st->deadline=0;
    st->request_cancelled=false;
}

void db_contract_deadline(PGconn *pg,double expires_at){
    contract_conn(pg)->deadline=expires_at;
}
bool db_contract_was_cancelled(PGconn *pg){
    return contract_conn(pg)->request_cancelled;
}

static PGresult *execute_query(ContractConn *st, const char *name, const char *sql, int n,
                               const char *const *vals, const int *lens, const int *fmts, int format,
                               DbReadWait wait, int client, bool *aborted, char *err, size_t errsz) {
    PGconn *pg = st->pg;
    if (st->cancelled && st->cancelled(st->cancel_context)) {
        *aborted = true;
        st->request_cancelled=true;
        copy_err(err,errsz,"request cancelled before query submission");
        return NULL;
    }
    int sent = name ? PQsendQueryPrepared(pg,name,n,vals,lens,fmts,format)
                    : PQsendQueryParams(pg,sql,n,NULL,vals,lens,fmts,format);
    if (!sent) return NULL;
    while ((wait || st->cancelled) && PQisBusy(pg)) {
        int ready;
        if (st->cancelled) {
            /* Transport polling cadence only. Never changes selection or a
             * query budget. A timeout here merely rechecks the caller. */
            pg_usec_time_t poll_us = 50000;
            if(st->deadline){
                double remaining=(st->deadline-now())*1e6;
                if(remaining<(double)poll_us)poll_us=remaining>1?(pg_usec_time_t)remaining:1;
            }
            if (st->cancelled(st->cancel_context)) ready=0;
            else {
                ready=PQsocketPoll(PQsocket(pg),1,0,PQgetCurrentTimeUSec()+poll_us);
                if (!ready) continue;
                if (ready>0 && wait) ready=wait(PQsocket(pg),client);
            }
        } else ready=wait(PQsocket(pg),client);
        if (ready <= 0) {
            *aborted = true;
            PGcancelConn *cancel = PQcancelCreate(pg);
            if (!cancel || !PQcancelBlocking(cancel))
                copy_err(err,errsz,cancel ? PQcancelErrorMessage(cancel) : "cannot create cancel connection");
            else {
                st->request_cancelled=ready==0 && st->cancelled && st->cancelled(st->cancel_context);
                copy_err(err,errsz,ready ? "transport wait failed" : st->request_cancelled ? "request cancelled" : "client disconnected");
            }
            if (cancel) PQcancelFinish(cancel);
            PGresult *pending;
            while ((pending = PQgetResult(pg)) != NULL) PQclear(pending);
            return NULL;
        }
        if (!PQconsumeInput(pg)) break;
    }
    PGresult *result = PQgetResult(pg), *next;
    while ((next = PQgetResult(pg)) != NULL) {
        PQclear(result);
        result = next;
    }
    return result;
}

static int path_mask_column(LpSqlId id)
{
    switch (id) {
        case LP_SQL_PHYSICALITIES:
        case LP_SQL_STORED_PATH_MASKS: return 2;
        case LP_SQL_LIBRARY_PAGE:
        case LP_SQL_CONTAINERS_ABOVE: return 3;
        case LP_SQL_HOLDERS:
        case LP_SQL_HOLDERS_WITH_STANDINGS:
        case LP_SQL_HOLDERS_WITH_STANDINGS_SCOPED:
        case LP_SQL_JOINT_HOLDERS:
        case LP_SQL_ELECTED_HOLDERS:
        case LP_SQL_FORWARD_HOLDERS: return 4;
        case LP_SQL_BRIDGE_EVIDENCE: return 7;
        case LP_SQL_LEADER_HANDLES: return 10;
        case LP_SQL_NAME_HANDLES: return 4;
        case LP_SQL_WALK_TRACE_HANDLES:
        case LP_SQL_ENTITY_WEB_HANDLES: return 14;
        default: return -1;
    }
}

PGresult *db_call_try(PGconn *pg, LpSqlId id, Args *a, char *err, size_t errsz) {
    ContractConn *st=pg ? contract_conn(pg):NULL;
    if(st && st->turn_error && st->reads.failed){
        copy_err(err,errsz,st->turn_error);
        return NULL;
    }
    char message[512]={0};
    PGresult *r=db_call_wait_try(pg,id,a,message,sizeof message,NULL,-1);
    if(!r){
        copy_err(err,errsz,message);
        if(st && st->turn_error){
            st->reads.failed=1;
            snprintf(st->turn_error,st->turn_capacity,"%s: %s",lp_sql_name(id),message);
        }
    }
    return r;
}

PGresult *db_call_wait_try(PGconn *pg, LpSqlId id, Args *a, char *err, size_t errsz,
                           DbReadWait wait, int client) {
    if (!pg || PQstatus(pg) != CONNECTION_OK) {
        copy_err(err, errsz, pg ? PQerrorMessage(pg) : "no database connection");
        return NULL;
    }
    if (id < 0 || id >= LP_SQL_COUNT) {
        copy_err(err, errsz, "invalid SQL catalog identifier");
        return NULL;
    }
    int n = a ? a->n : 0;
    if (n != SQL_META[id].arity) {
        if (err && errsz) snprintf(err, errsz, "SQL contract %s expects %d args, got %d", SQL_META[id].name, SQL_META[id].arity, n);
        return NULL;
    }

    ContractConn *st = contract_conn(pg);
    if (SQL_META[id].arity == 0 && is_utility_sql(SQL_META[id].sql)) {
        ContractPlan *plan = &st->plans[id];
        if (!plan->expanded) {
            const DbBinding *b = NULL;
            if (needs_extension_binding(SQL_META[id].sql)) {
                b = db_contract_binding(pg, err, errsz);
                if (!b) return NULL;
            }
            plan->expanded = expand_sql(SQL_META[id].sql, b);
        }
        PGresult *r = PQexec(pg, plan->expanded);
        count_data_result(st,r);
        db_traffic_count_command();
        ExecStatusType est = r ? PQresultStatus(r) : PGRES_FATAL_ERROR;
        if (est != PGRES_TUPLES_OK && est != PGRES_COMMAND_OK) {
            copy_err(err, errsz, PQerrorMessage(pg));
            PQclear(r);
            return NULL;
        }
        return r;
    }

    char stmt_name[24];
    if (prepare_contract_stmt(pg, st, id, stmt_name, sizeof stmt_name, err, errsz) != 0) return NULL;

    const char *vals[sizeof(BindWidth)] = { 0 };
    int lens[sizeof(BindWidth)] = { 0 }, fmts[sizeof(BindWidth)] = { 0 };
    uint32_t id_oid = 0;
    for (int i = 0; i < n; i++) {
        SqlArg *s = &a->a[i];
        if (s->binary == SQL_NULL) {
            vals[i] = NULL;
            lens[i] = 0;
            fmts[i] = 1;
        } else if (s->binary == SQL_TEXT) {
            vals[i] = (const char *)s->b.b;
            lens[i] = 0;
            fmts[i] = 0;
        } else {
            if (s->binary == SQL_ID_ARRAY && s->b.n >= 12) {
                if (!id_oid) {
                    const DbBinding *b = db_contract_binding(pg, err, errsz);
                    if (!b) return NULL;
                    id_oid = b->id_type;
                }
                uint8_t *p = s->b.b + 8;
                p[0] = (uint8_t)(id_oid >> 24);
                p[1] = (uint8_t)(id_oid >> 16);
                p[2] = (uint8_t)(id_oid >> 8);
                p[3] = (uint8_t)id_oid;
            }
            vals[i] = s->b.b ? (const char *)s->b.b : "";
            lens[i] = (int)s->b.n;
            fmts[i] = 1;
        }
    }

    if(st->cancelled && st->cancelled(st->cancel_context)){
        st->request_cancelled=true;
        copy_err(err,errsz,"request cancelled before lookup");
        return NULL;
    }
    const DbReadScope *scope=db_cache_active(pg);
    lp_id cache_key={{0}};
    PGresult *cached=db_cache_lookup(scope,id,n,vals,lens,fmts,&cache_key);
    if(cached){
        /* Charge the same logical envelope for a warm or cold neighborhood. */
        count_data_result(st,cached);
        return cached;
    }
    const int timed = os_config()->times;
    int attempts = 1;
    if (timed)
        fprintf(stderr,"[TIME] begin backend=%d contract=%s\n",PQbackendPID(pg),SQL_META[id].name);
    double started = timed ? now() : 0.0;
    bool aborted = false;
    PGresult *r = execute_query(st,stmt_name,NULL,n,vals,lens,fmts,1,wait,client,&aborted,err,errsz);
    db_traffic_count_command();
    if (aborted) return NULL;
    ExecStatusType est = r ? PQresultStatus(r) : PGRES_FATAL_ERROR;
    if (est != PGRES_TUPLES_OK && est != PGRES_COMMAND_OK) {
        const char *sqlstate = r ? PQresultErrorField(r, PG_DIAG_SQLSTATE) : NULL;
        if (sqlstate && strcmp(sqlstate, "26000") == 0) {
            /* Prepared statement was evicted (e.g. DEALLOCATE ALL / pooler reset); re-prepare once. */
            attempts++;
            PQclear(r);
            st->plans[id].ready = 0;
            if (prepare_contract_stmt(pg, st, id, stmt_name, sizeof stmt_name, err, errsz) != 0) {
                if (timed) fprintf(stderr,"[TIME] failed backend=%d contract=%s phase=prepare\n",
                                   PQbackendPID(pg),SQL_META[id].name);
                return NULL;
            }
            r = execute_query(st,stmt_name,NULL,n,vals,lens,fmts,1,wait,client,&aborted,err,errsz);
            db_traffic_count_command();
            if (aborted) return NULL;
            est = r ? PQresultStatus(r) : PGRES_FATAL_ERROR;
        }
    }
    if (est != PGRES_TUPLES_OK && est != PGRES_COMMAND_OK) {
        if (timed) fprintf(stderr,"[TIME] failed backend=%d contract=%s phase=execute attempts=%d elapsed=%.3fms\n",
                           PQbackendPID(pg),SQL_META[id].name,attempts,(now()-started)*1000.0);
        copy_err(err, errsz, r ? PQresultErrorMessage(r) : PQerrorMessage(pg));
        PQclear(r);
        return NULL;
    }
    int mask=path_mask_column(id);
    if (mask>=0) {
        bool ok=PQnfields(r)>mask && PQfformat(r,mask)==1 && PQfsize(r,mask)==sizeof(lp_mask256);
        for (int i=0;ok && i<PQntuples(r);i++) {
            if (PQgetisnull(r,i,mask)) {
                ok=id==LP_SQL_NAME_HANDLES ? (!PQgetisnull(r,i,2) && col_i16(r,i,2)==0) :
                   (mask==4 && col_bool(r,i,6)) || (id==LP_SQL_BRIDGE_EVIDENCE && PQgetisnull(r,i,5)) ||
                   (id==LP_SQL_LEADER_HANDLES && !PQgetisnull(r,i,9) && col_i16(r,i,9)==0);
            } else ok=PQgetlength(r,i,mask)==sizeof(lp_mask256);
        }
        if (!ok) {
            copy_err(err,errsz,"invalid binary physicality mask, expected mask256. Verify the installed SQL extension");
            PQclear(r);
            return NULL;
        }
    }
    db_cache_store(scope,&cache_key,r);
    count_data_result(st,r);
    if (timed)
        fprintf(stderr,"[TIME] probe=%" PRIu64 " contract=%s rows=%d elapsed=%.3fms backend=%d attempts=%d\n",
                st->reads.probes, SQL_META[id].name, PQntuples(r), (now()-started)*1000.0,
                PQbackendPID(pg), attempts);
    return r;
}

/* Unlike a fixed contract, the installed read operation's record type is
 * known only after discovery. Identifiers and the output projection come
 * from the catalog. Client values travel as a single bound JSON record.
 * Up to LP_READ_OP_CACHE_MAX distinct (signature, has_limit) shapes are
 * prepared per connection to avoid repeated parse/analyze/plan overhead. */
PGresult *db_invoke_read_operation(PGconn *pg, const PGresult *catalog, const char *json, int64_t max_rows) {
    if (!pg || !catalog || PQresultStatus(catalog) != PGRES_TUPLES_OK ||
        PQntuples(catalog) != 1 || PQnfields(catalog) != 6 || max_rows < 0 || max_rows == INT64_MAX)
        return NULL;
    int count = atoi(PQgetvalue(catalog, 0, 1));
    if (count < 0 || (count && (!json || PQgetisnull(catalog, 0, 4)))) return NULL;
    const char *sig = PQgetvalue(catalog, 0, 0);
    int has_limit = max_rows > 0 ? 1 : 0;

    const char *values[2] = { NULL, NULL };
    int nparams = 0;
    char lim_buf[32];
    if (count) values[nparams++] = json;
    if (has_limit) {
        snprintf(lim_buf, sizeof lim_buf, "%" PRId64, max_rows + 1);
        values[nparams++] = lim_buf;
    }

    ContractConn *st = contract_conn(pg);
    bool aborted = false;
    ReadOpPlan *slot = NULL;
    if (sig && *sig) {
        for (int i = 0; i < st->n_read_ops; i++) {
            if (st->read_ops[i].has_limit == has_limit && strcmp(st->read_ops[i].sig, sig) == 0) {
                slot = &st->read_ops[i];
                break;
            }
        }
        if (!slot && st->n_read_ops < LP_READ_OP_CACHE_MAX) {
            int idx = st->n_read_ops++;
            slot = &st->read_ops[idx];
            slot->sig = strdup(sig);
            slot->has_limit = has_limit;
            slot->ready = 0;
            snprintf(slot->stmt_name, sizeof slot->stmt_name, "lp_ro%02d", idx);
            if (!slot->sig) {
                st->n_read_ops--;
                slot = NULL;
            }
        }
    }

    if (slot && slot->ready) {
        PGresult *result = execute_query(st,slot->stmt_name,NULL,nparams,nparams ? values : NULL,NULL,NULL,0,NULL,-1,&aborted,NULL,0);
        db_traffic_count_command();
        const char *sqlstate = result ? PQresultErrorField(result, PG_DIAG_SQLSTATE) : NULL;
        if (!sqlstate || strcmp(sqlstate, "26000") != 0)
            return result;
        PQclear(result);
        slot->ready = 0;
    }

    lp_buf sql = {0};
    lp_buf_fmt(&sql, "SELECT row_to_json(v) FROM (SELECT %s FROM ", PQgetvalue(catalog, 0, 5));
    if (count) lp_buf_fmt(&sql, "pg_catalog.jsonb_to_record($1::jsonb) AS x(%s), LATERAL ", PQgetvalue(catalog, 0, 4));
    lp_buf_fmt(&sql, "%s(", PQgetvalue(catalog, 0, 3));
    for (int i = 0; i < count; i++) lp_buf_fmt(&sql, "%sx.a%d", i ? "," : "", i + 1);
    lp_buf_cstr(&sql, ") AS r) AS v");
    /* One extra row distinguishes an exact fit from a truncated response. */
    if (has_limit) lp_buf_fmt(&sql, " LIMIT $%d::bigint", nparams);
    lp_buf_byte(&sql, 0);

    PGresult *result = NULL;
    if (slot) {
        PGresult *prep = PQprepare(pg, slot->stmt_name, (char *)sql.b, nparams, NULL);
        if (prep && PQresultStatus(prep) == PGRES_COMMAND_OK) {
            PQclear(prep);
            slot->ready = 1;
            result = execute_query(st,slot->stmt_name,NULL,nparams,nparams ? values : NULL,NULL,NULL,0,NULL,-1,&aborted,NULL,0);
            db_traffic_count_command();
        } else {
            PQclear(prep);
            result = execute_query(st,NULL,(char *)sql.b,nparams,nparams ? values : NULL,NULL,NULL,0,NULL,-1,&aborted,NULL,0);
            db_traffic_count_command();
        }
    } else {
        result = execute_query(st,NULL,(char *)sql.b,nparams,nparams ? values : NULL,NULL,NULL,0,NULL,-1,&aborted,NULL,0);
        db_traffic_count_command();
    }
    lp_buf_free(&sql);
    return result;
}

PGresult *db_call(PGconn *pg, LpSqlId id, Args *a) {
    char err[512];
    PGresult *r = db_call_try(pg, id, a, err, sizeof err);
    if (!r) {
        if(pg && contract_conn(pg)->turn_error)return NULL;
        fprintf(stderr, "postgres contract %s: %s\n", lp_sql_name(id), err);
        exit(1);
    }
    return r;
}

int db_exec_contract_try(PGconn *pg, LpSqlId id, Args *a, char *err, size_t errsz) {
    PGresult *r = db_call_try(pg, id, a, err, errsz);
    if (!r) return -1;
    PQclear(r);
    return 0;
}

int db_exec_contract(PGconn *pg, LpSqlId id, Args *a) {
    PGresult *r = db_call(pg, id, a);
    PQclear(r);
    return 0;
}

int db_tx(PGconn *pg, LpSqlId id) {
    return db_exec_contract(pg, id, NULL);
}

int db_tx_try(PGconn *pg, LpSqlId id, char *err, size_t errsz) {
    return db_exec_contract_try(pg, id, NULL, err, errsz);
}

