#include "engine.h"
#include "laplace/os.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int valid_ident_part(const char *s, size_t n) {
    if (!n || n > 63) return 0;
    if (!((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z') || s[0] == '_')) return 0;
    for (size_t i = 1; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return 0;
    }
    return 1;
}

static int format_escaped_rel(PGconn *pg, const char *rel, char *out, size_t osz) {
    if (!rel || !*rel) return -1;
    const char *dot = strchr(rel, '.');
    if (dot) {
        if (strchr(dot + 1, '.')) return -1;
        size_t sn = (size_t)(dot - rel), tn = strlen(dot + 1);
        if (!valid_ident_part(rel, sn) || !valid_ident_part(dot + 1, tn)) return -1;
        char *qs = PQescapeIdentifier(pg, rel, sn), *qt = PQescapeIdentifier(pg, dot + 1, tn);
        if (!qs || !qt) { PQfreemem(qs); PQfreemem(qt); return -1; }
        int w = snprintf(out, osz, "%s.%s", qs, qt);
        PQfreemem(qs);
        PQfreemem(qt);
        return (w > 0 && (size_t)w < osz) ? 0 : -1;
    }
    size_t tn = strlen(rel);
    if (!valid_ident_part(rel, tn)) return -1;
    char *qt = PQescapeIdentifier(pg, rel, tn);
    if (!qt) return -1;
    int w = snprintf(out, osz, "%s", qt);
    PQfreemem(qt);
    return (w > 0 && (size_t)w < osz) ? 0 : -1;
}

static int exec_direct(PGconn *pg, const char *sql) {
    PGresult *r = PQexec(pg, sql);
    db_traffic_count_command();
    ExecStatusType st = r ? PQresultStatus(r) : PGRES_FATAL_ERROR;
    int ok = (st == PGRES_COMMAND_OK || st == PGRES_TUPLES_OK);
    if (!ok) fprintf(stderr, "%s", PQerrorMessage(pg));
    PQclear(r);
    return ok ? 0 : -1;
}

int db_stage_drop(PGconn *pg, const char *const *tables, size_t n) {
    if (!n) return 0;
    lp_buf sql = { 0 };
    lp_buf_put(&sql, "DROP TABLE ", 11);
    for (size_t i = 0; i < n; i++) {
        char q[200];
        if (format_escaped_rel(pg, tables[i], q, sizeof q) != 0) {
            lp_buf_free(&sql);
            return -1;
        }
        if (i) lp_buf_put(&sql, ",", 1);
        lp_buf_put(&sql, q, strlen(q));
    }
    lp_buf_put(&sql, "", 1);
    int rc = exec_direct(pg, (const char *)sql.b);
    lp_buf_free(&sql);
    return rc;
}

int db_stage_create_pair(PGconn *pg, const char *entity_tbl, const char *path_tbl) {
    char qe[200], qp[200], sql[1280];
    if (format_escaped_rel(pg, entity_tbl, qe, sizeof qe) != 0 ||
        format_escaped_rel(pg, path_tbl, qp, sizeof qp) != 0)
        return -1;
    int n = snprintf(sql, sizeof sql,
        "CREATE UNLOGGED TABLE %s (LIKE stage.entity INCLUDING DEFAULTS, present boolean NOT NULL) WITH (autovacuum_enabled = false, toast.autovacuum_enabled = false);"
        "ALTER TABLE %s ALTER coord DROP NOT NULL, ALTER hilbert DROP NOT NULL;"
        "CREATE UNLOGGED TABLE %s (LIKE stage.physicality INCLUDING DEFAULTS, present boolean NOT NULL) WITH (autovacuum_enabled = false, toast.autovacuum_enabled = false);"
        "ALTER TABLE %s ALTER path DROP NOT NULL",
        qe, qe, qp, qp);
    if (n <= 0 || (size_t)n >= sizeof sql) return -1;
    return exec_direct(pg, sql);
}

int db_stage_create_series(PGconn *pg, const char *delta_tbl, const char *pending_tbl, const char *wit_tbl, const char *affected_tbl) {
    const DbBinding *b = db_contract_binding(pg, NULL, 0);
    if (!b) return -1;
    char qd[200], qp[200], qw[200], qa[200], sql[2304];
    if (format_escaped_rel(pg, delta_tbl, qd, sizeof qd) != 0 ||
        format_escaped_rel(pg, pending_tbl, qp, sizeof qp) != 0 ||
        format_escaped_rel(pg, wit_tbl, qw, sizeof qw) != 0 ||
        format_escaped_rel(pg, affected_tbl, qa, sizeof qa) != 0)
        return -1;
    int n = snprintf(sql, sizeof sql,
        "CREATE UNLOGGED TABLE %s (LIKE stage.attestation INCLUDING DEFAULTS, wins double precision NOT NULL) WITH (autovacuum_enabled = false);"
        "CREATE UNLOGGED TABLE %s (LIKE stage.attestation INCLUDING DEFAULTS, wins double precision NOT NULL,"
        " CHECK(games > 0 AND games <= 9007199254740992 AND wins >= 0 AND wins <= games)) WITH (autovacuum_enabled = false, fillfactor = 75);"
        "CREATE UNIQUE INDEX ON %s (claim, witness, lineage) NULLS NOT DISTINCT;"
        "CREATE UNLOGGED TABLE %s (id %s.blake3 PRIMARY KEY, lineage %s.blake3, trust double precision NOT NULL) WITH (autovacuum_enabled = false);"
        "CREATE UNLOGGED TABLE %s (claim %s.blake3 PRIMARY KEY) WITH (autovacuum_enabled = false)",
        qd, qp, qp, qw, b->native_schema, b->native_schema, qa, b->native_schema);
    if (n <= 0 || (size_t)n >= sizeof sql) return -1;
    return exec_direct(pg, sql);
}

int db_stage_create_series_partitioned(PGconn *pg, const char *pending_tbl, const char *wit_tbl) {
    const DbBinding *b = db_contract_binding(pg, NULL, 0);
    if (!b) return -1;
    char qp[200], qw[200];
    if (format_escaped_rel(pg, pending_tbl, qp, sizeof qp) != 0 ||
        format_escaped_rel(pg, wit_tbl, qw, sizeof qw) != 0)
        return -1;
    lp_buf sql = { 0 };
    char head[1024];
    int n = snprintf(head, sizeof head,
        "CREATE TABLE %s (LIKE stage.attestation INCLUDING DEFAULTS INCLUDING INDEXES, wins double precision NOT NULL, claim_tier smallint,"
        " CHECK(games > 0 AND games <= 9007199254740992 AND wins >= 0 AND wins <= games)) PARTITION BY RANGE (claim);"
        "CREATE UNLOGGED TABLE %s (id %s.blake3 PRIMARY KEY, lineage %s.blake3, trust double precision NOT NULL) WITH (autovacuum_enabled = false);",
        qp, qw, b->native_schema, b->native_schema);
    if (n <= 0 || (size_t)n >= sizeof head) return -1;
    lp_buf_put(&sql, head, (size_t)n);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        char part_name[128], qpart[220], lo[48], hi[48], stmt[768];
        snprintf(part_name, sizeof part_name, "%s_%c", pending_tbl, hex[i]);
        if (format_escaped_rel(pg, part_name, qpart, sizeof qpart) != 0) {
            lp_buf_free(&sql);
            return -1;
        }
        if (i == 0) snprintf(lo, sizeof lo, "MINVALUE");
        else snprintf(lo, sizeof lo, "'%c0000000000000000000000000000000'", hex[i]);
        if (i == 15) snprintf(hi, sizeof hi, "MAXVALUE");
        else snprintf(hi, sizeof hi, "'%c0000000000000000000000000000000'", hex[i + 1]);
        int m = snprintf(stmt, sizeof stmt,
            "CREATE UNLOGGED TABLE %s PARTITION OF %s FOR VALUES FROM (%s) TO (%s) WITH (autovacuum_enabled = false);",
            qpart, qp, lo, hi);
        if (m <= 0 || (size_t)m >= sizeof stmt) {
            lp_buf_free(&sql);
            return -1;
        }
        lp_buf_put(&sql, stmt, (size_t)m);
    }
    lp_buf_put(&sql, "", 1);
    int rc = exec_direct(pg, (const char *)sql.b);
    lp_buf_free(&sql);
    return rc;
}

int db_stage_create_attestation(PGconn *pg, const char *tbl) {
    char qt[200];
    if (format_escaped_rel(pg, tbl, qt, sizeof qt) != 0) return -1;
    lp_buf sql = { 0 };
    lp_buf_fmt(&sql, "CREATE UNLOGGED TABLE %s (LIKE stage.attestation INCLUDING DEFAULTS) WITH (autovacuum_enabled = false)", qt);
    lp_buf_byte(&sql, 0);
    int rc = exec_direct(pg, (const char *)sql.b);
    lp_buf_free(&sql);
    return rc;
}

/* A loader relies on the closures it observes across multiple commits.
 * Keep other loaders concurrent, but exclude reclamation until the
 * control connection closes. Maintenance takes its snapshot only after
 * the last loader has published, even if it had to wait for that loader. */
int db_hold_ingest_closure(PGconn *pg) {
    return exec_direct(pg, "SELECT pg_catalog.pg_advisory_lock_shared(1279348803, -2)");
}

static int begin_maintenance(PGconn *pg,bool wait) {
    const DbBinding *b = db_contract_binding(pg, NULL, 0);
    if (!b) return -1;
    /* A multi-statement simple query shares an implicit transaction. Finish
     * the session lock request before BEGIN takes the maintenance snapshot. */
    if (PQtransactionStatus(pg) != PQTRANS_IDLE) {
        fputs("maintenance requires an idle database connection\n", stderr);
        return -1;
    }
    if (!wait) {
        PGresult *r=PQexec(pg,"SELECT pg_catalog.pg_try_advisory_lock(1279348803, -2)");
        db_traffic_count_command();
        bool ok=r && PQresultStatus(r)==PGRES_TUPLES_OK && PQntuples(r)==1 && *PQgetvalue(r,0,0)=='t';
        PQclear(r);
        if(!ok)return -1;
    } else if (exec_direct(pg, "SELECT pg_catalog.pg_advisory_lock(1279348803, -2)") != 0)
        return -1;
    lp_buf sql = { 0 };
    lp_buf_fmt(&sql,
        "BEGIN ISOLATION LEVEL REPEATABLE READ;"
        " LOCK TABLE %s.attestation IN SHARE ROW EXCLUSIVE MODE%s",
        b->native_schema,wait?"":" NOWAIT");
    lp_buf_byte(&sql, 0);
    int rc = exec_direct(pg, (const char *)sql.b);
    lp_buf_free(&sql);
    return rc;
}

int db_ddl_begin_maintenance(PGconn *pg){return begin_maintenance(pg,true);}
int db_ddl_try_maintenance(PGconn *pg){return begin_maintenance(pg,false);}

int db_ddl_end_maintenance(PGconn *pg) {
    return exec_direct(pg, "SELECT pg_catalog.pg_advisory_unlock(1279348803, -2)");
}

int db_ddl_create_db(PGconn *pg, const char *dbname) {
    char *id = PQescapeIdentifier(pg, dbname, strlen(dbname));
    if (!id) return -1;
    lp_buf sql = { 0 };
    lp_buf_fmt(&sql, "CREATE DATABASE %s", id);
    lp_buf_byte(&sql, 0);
    PQfreemem(id);
    int rc = exec_direct(pg, (const char *)sql.b);
    lp_buf_free(&sql);
    return rc;
}

int db_ddl_drop_db(PGconn *pg, const char *dbname) {
    char *id = PQescapeIdentifier(pg, dbname, strlen(dbname));
    if (!id) return -1;
    lp_buf sql = { 0 };
    lp_buf_fmt(&sql, "DROP DATABASE %s WITH (FORCE)", id);
    lp_buf_byte(&sql, 0);
    PQfreemem(id);
    int rc = exec_direct(pg, (const char *)sql.b);
    lp_buf_free(&sql);
    return rc;
}

int db_ddl_create_schema(PGconn *pg, const char *schema) {
    char *id = PQescapeIdentifier(pg, schema, strlen(schema));
    if (!id) return -1;
    lp_buf sql = { 0 };
    lp_buf_fmt(&sql, "CREATE SCHEMA IF NOT EXISTS %s", id);
    lp_buf_byte(&sql, 0);
    PQfreemem(id);
    int rc = exec_direct(pg, (const char *)sql.b);
    lp_buf_free(&sql);
    return rc;
}

int db_ddl_create_postgis(PGconn *pg) {
    return exec_direct(pg, "CREATE EXTENSION IF NOT EXISTS postgis SCHEMA public");
}

int db_ddl_create_laplace(PGconn *pg, const char *schema) {
    char *id = PQescapeIdentifier(pg, schema, strlen(schema));
    if (!id) return -1;
    lp_buf sql = { 0 };
    lp_buf_fmt(&sql, "CREATE EXTENSION IF NOT EXISTS laplace SCHEMA %s", id);
    lp_buf_byte(&sql, 0);
    PQfreemem(id);
    int rc = exec_direct(pg, (const char *)sql.b);
    lp_buf_free(&sql);
    return rc;
}

int db_ddl_update_laplace(PGconn *pg, const char *version) {
    if (PQtransactionStatus(pg) != PQTRANS_INTRANS) {
        fputs("extension update requires the deployment transaction\n", stderr);
        return -1;
    }
    char *lit = PQescapeLiteral(pg, version, strlen(version));
    if (!lit) return -1;
    lp_buf sql = { 0 };
    /* Publication follows the module, index and catalog checks in cmd_deploy. */
    lp_buf_fmt(&sql, "SET LOCAL lock_timeout = '20s'; ALTER EXTENSION laplace UPDATE TO %s", lit);
    lp_buf_byte(&sql, 0);
    PQfreemem(lit);
    int rc = exec_direct(pg, (const char *)sql.b);
    lp_buf_free(&sql);
    return rc;
}

static int valid_unquoted_guc_value(const char *s) {
    if (!s || !*s) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '_' || *p == '.' || *p == '-' || *p == '+'))
            return 0;
    }
    return 1;
}

int db_ddl_alter_db_setting(PGconn *pg, const char *dbname, const char *setting, const char *value, int quote_text) {
    if (!valid_ident_part(setting, strlen(setting)) && !strchr(setting, '.')) return -1;
    if (!quote_text && !valid_unquoted_guc_value(value)) return -1;
    char qset[160];
    if (format_escaped_rel(pg, setting, qset, sizeof qset) != 0) return -1;
    char *qdb = PQescapeIdentifier(pg, dbname, strlen(dbname));
    char *qval = quote_text ? PQescapeLiteral(pg, value, strlen(value)) : NULL;
    if (!qdb || (quote_text && !qval)) {
        PQfreemem(qdb);
        if (qval) PQfreemem(qval);
        return -1;
    }
    lp_buf sql = { 0 };
    lp_buf_fmt(&sql, "ALTER DATABASE %s SET %s = %s", qdb, qset, quote_text ? qval : value);
    lp_buf_byte(&sql, 0);
    int rc = exec_direct(pg, (const char *)sql.b);
    lp_buf_free(&sql);
    PQfreemem(qdb);
    if (qval) PQfreemem(qval);
    return rc;
}

int db_ddl_install_restore_bindings(PGconn *pg, const char *module_path) {
    const DbBinding *b = db_contract_binding(pg, NULL, 0);
    if (!b) return -1;
    char *lit = PQescapeLiteral(pg, module_path, strlen(module_path));
    if (!lit) return -1;
    lp_buf sql = { 0 };
    lp_buf_fmt(&sql,
        "CREATE OR REPLACE FUNCTION %s.laplace_restore_function_bindings() RETURNS void"
        " AS %s, 'laplace_restore_function_bindings' LANGUAGE c VOLATILE PARALLEL UNSAFE",
        b->native_schema, lit);
    lp_buf_byte(&sql, 0);
    PQfreemem(lit);
    int rc = exec_direct(pg, (const char *)sql.b);
    lp_buf_free(&sql);
    return rc;
}

void db_copy_open_stage_pair(lp_copy *c, PGconn *pg, const char *entity_tbl, const char *path_tbl) {
    char qe[200], qp[200], sql[512];
    if (format_escaped_rel(pg, entity_tbl, qe, sizeof qe) != 0 ||
        format_escaped_rel(pg, path_tbl, qp, sizeof qp) != 0) {
        fprintf(stderr, "invalid stage pair table identifiers\n");
        exit(1);
    }
    snprintf(sql, sizeof sql,
        "BEGIN;COPY %s (id,coord,hilbert,mask,present) FROM STDIN (FORMAT binary);"
        "COPY %s (entity,tier,path,mask,present) FROM STDIN (FORMAT binary);COMMIT",
        qe, qp);
    copy_open(c, pg, sql);
}

void db_copy_open_stage_delta(lp_copy *c, PGconn *pg, const char *delta_tbl) {
    char qd[200], sql[384];
    if (format_escaped_rel(pg, delta_tbl, qd, sizeof qd) != 0) {
        fprintf(stderr, "invalid stage delta table identifier\n");
        exit(1);
    }
    snprintf(sql, sizeof sql,
        "BEGIN;COPY %s (claim,witness,lineage,games,tokens,score,\"position\",trust,wins) FROM STDIN (FORMAT binary)",
        qd);
    copy_open(c, pg, sql);
}

void db_copy_open_stage_pending(lp_copy *c, PGconn *pg, const char *pending_tbl) {
    char qp[200], sql[384];
    if (format_escaped_rel(pg, pending_tbl, qp, sizeof qp) != 0) {
        fprintf(stderr, "invalid stage pending table identifier\n");
        exit(1);
    }
    snprintf(sql, sizeof sql,
        "BEGIN;COPY %s (claim,witness,lineage,games,tokens,score,\"position\",trust,wins,claim_tier) FROM STDIN (FORMAT binary);COMMIT",
        qp);
    copy_open(c, pg, sql);
}

void db_copy_open_stage_witnesses(lp_copy *c, PGconn *pg, const char *wit_tbl) {
    char qw[200], sql[256];
    if (format_escaped_rel(pg, wit_tbl, qw, sizeof qw) != 0) {
        fprintf(stderr, "invalid stage witness table identifier\n");
        exit(1);
    }
    snprintf(sql, sizeof sql, "COPY %s (id,lineage,trust) FROM STDIN (FORMAT binary)", qw);
    copy_open(c, pg, sql);
}
