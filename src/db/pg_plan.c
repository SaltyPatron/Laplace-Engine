/* Connection-local read-snapshot lifecycle and notice routing. */
#include "pg_plan.h"
#include "read_cache.h"
#include "laplace/os.h"
#include "libpq-events.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char *snapshot; DbReadScope scope; int stamped; } ReadConnection;

static void notice(void *context,const PGresult *result){
    const char *severity=PQresultErrorField(result,PG_DIAG_SEVERITY_NONLOCALIZED);
    /* The caller must enable both native timing and session-local DEBUG1.
     * Forward only operator counters, never SQL, parameter values, source
     * text, the server's DETAIL field or unrelated debug notices. */
    if(severity && !strcmp(severity,"DEBUG") && os_config()->times){
        const char *msg=PQresultErrorField(result,PG_DIAG_MESSAGE_PRIMARY);
        if(msg && !strncmp(msg,"Laplace ",8) && !strpbrk(msg,"\r\n") &&
           (!strncmp(msg+8,"GIN ",4) || !strncmp(msg+8,"bitmap ",7) ||
            !strncmp(msg+8,"masked ",7) || !strncmp(msg+8,"proof keys: ",12) ||
            !strncmp(msg+8,"posting pages ",14) || !strncmp(msg+8,"posting pairs ",14) ||
            !strncmp(msg+8,"posting statistics: ",20) ||
            !strncmp(msg+8,"salience excluded ",18) || strstr(msg+8," bitmap keys=") ||
            !strncmp(msg+8,"covering index-only ",20)))
            fprintf(stderr,"[PG] backend=%d %s\n",PQbackendPID((PGconn *)context),msg+8);
        return;
    }
    if(!severity || !strcmp(severity,"WARNING") || !strcmp(severity,"ERROR") ||
       !strcmp(severity,"FATAL") || !strcmp(severity,"PANIC"))fputs(PQresultErrorMessage(result),stderr);
}
void db_notices(PGconn *pg){PQsetNoticeReceiver(pg,notice,pg);}

static void connection_clear(ReadConnection *state){
    free(state->snapshot);state->snapshot=NULL;state->stamped=0;
}

static int prepared_event(PGEventId event, void *info, void *context){
    (void)context;
    if(event==PGEVT_REGISTER){
        PGconn *pg=((PGEventRegister *)info)->conn;
        ReadConnection *state=calloc(1,sizeof *state);
        if(!state)return 0;
        if(!PQsetInstanceData(pg,prepared_event,state)){free(state);return 0;}
    }else if(event==PGEVT_CONNRESET || event==PGEVT_CONNDESTROY){
        PGconn *pg=event==PGEVT_CONNRESET?((PGEventConnReset *)info)->conn:((PGEventConnDestroy *)info)->conn;
        ReadConnection *state=PQinstanceData(pg,prepared_event);
        if(state){
            connection_clear(state);
            if(event==PGEVT_CONNDESTROY)free(state);
        }
    }
    return 1;
}
static ReadConnection *connection_state(PGconn *pg){
    ReadConnection *state=PQinstanceData(pg,prepared_event);
    if(!state){
        if(!PQregisterEventProc(pg,prepared_event,"Laplace read scope",NULL)){
            fputs("cannot register the database read scope owner\n",stderr);exit(1);
        }
        state=PQinstanceData(pg,prepared_event);
    }
    return state;
}
void db_cache_bind(PGconn *pg,DbReadCache *cache){connection_state(pg)->scope.cache=cache;}
DbReadCache *db_cache_bound(PGconn *pg){
    ReadConnection *state=PQinstanceData(pg,prepared_event);
    return state?state->scope.cache:NULL;
}
const DbReadScope *db_cache_active(PGconn *pg){
    ReadConnection *state=PQinstanceData(pg,prepared_event);
    return state && state->snapshot && state->stamped && PQtransactionStatus(pg)==PQTRANS_INTRANS ?
           &state->scope:NULL;
}
const char *db_read_snapshot(PGconn *pg){return connection_state(pg)->snapshot;}
int db_read_end(PGconn *pg){
    ReadConnection *state=connection_state(pg);if(!state->snapshot)return 1;
    PGTransactionStatusType status=PQtransactionStatus(pg);
    if(status!=PQTRANS_IDLE){
        if(status!=PQTRANS_INTRANS && status!=PQTRANS_INERROR)return 0;
        PGresult *r=PQexec(pg,"ROLLBACK");int ok=PQresultStatus(r)==PGRES_COMMAND_OK;PQclear(r);
        if(!ok)return 0;
    }
    connection_clear(state);return 1;
}
/* Export and stamp the same read view in one round trip. Export identifiers
 * are unique even for equivalent views. Retain the actual MVCC horizon and
 * in-flight set, plus the authority and session context, in the cache key. */
#define READ_STAMP "pg_catalog.json_build_array(pg_catalog.pg_current_snapshot()::text," \
                   "pg_catalog.current_database(),current_user,pg_catalog.current_schemas(true)," \
                   "pg_catalog.pg_postmaster_start_time(),pg_catalog.current_setting('laplace.ingest_generation',true))::text"
static int stamp_read(ReadConnection *state,PGresult *r,int column){
    state->stamped=PQresultStatus(r)==PGRES_TUPLES_OK && PQntuples(r)==1 &&
        !PQgetisnull(r,0,column) && lp_blake3_128((const uint8_t *)PQgetvalue(r,0,column),
            (size_t)PQgetlength(r,0,column),&state->scope.generation);
    return state->stamped;
}
int db_read_begin(PGconn *pg,const char *snapshot){
    ReadConnection *state=connection_state(pg);
    if(state->snapshot || PQtransactionStatus(pg)!=PQTRANS_IDLE)return 0;
    PGresult *r;int ok=0;
    if(snapshot){
        char *quoted=PQescapeLiteral(pg,snapshot,strlen(snapshot));
        if(!quoted)goto failed;
        const char *prefix="BEGIN ISOLATION LEVEL REPEATABLE READ, READ ONLY; SET TRANSACTION SNAPSHOT ";
        size_t plen=strlen(prefix),qlen=strlen(quoted);
        char *sql=malloc(plen+qlen+1);
        if(!sql){PQfreemem(quoted);goto failed;}
        memcpy(sql,prefix,plen);memcpy(sql+plen,quoted,qlen+1);PQfreemem(quoted);
        r=PQexec(pg,sql);free(sql);
        ok=PQresultStatus(r)==PGRES_COMMAND_OK;PQclear(r);
        if(ok)state->snapshot=strdup(snapshot);
        if(ok && state->snapshot && state->scope.cache){
            r=PQexec(pg,"SELECT " READ_STAMP);
            ok=stamp_read(state,r,0);
            PQclear(r);
        }
    }else{
        r=PQexec(pg,state->scope.cache?
            "BEGIN ISOLATION LEVEL REPEATABLE READ, READ ONLY; SELECT pg_catalog.pg_export_snapshot()," READ_STAMP :
            "BEGIN ISOLATION LEVEL REPEATABLE READ, READ ONLY; SELECT pg_catalog.pg_export_snapshot()");
        ok=PQresultStatus(r)==PGRES_TUPLES_OK && PQntuples(r)==1;
        if(ok && state->scope.cache)ok=stamp_read(state,r,1);
        if(ok)state->snapshot=strdup(PQgetvalue(r,0,0));
        PQclear(r);
    }
    if(ok && state->snapshot)return 1;
failed:
    connection_clear(state);
    r=PQexec(pg,"ROLLBACK");PQclear(r);return 0;
}
