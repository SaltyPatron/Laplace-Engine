/* Observe the real query on a second connection before signalling. An
 * early return, timeout, dropped connection or different PID is a failure. */
#include "test_common.h"
#include <omp.h>

typedef struct {
    PGconn *target, *observer;
    int pid;
    double requested;
} CancelProbe;

static int32_t active_salience(void *arg)
{
    CancelProbe *p=arg;
    if(PQtransactionStatus(p->target)!=PQTRANS_ACTIVE)return 0;
    PGresult *r=db_call(p->observer,LP_SQL_MCP_ACTIVITY,NULL);
    int found=0;
    for(int i=0;i<PQntuples(r);i++){
        if(col_i32(r,i,0)==p->pid && !strcmp(col_str(r,i,2),"active") &&
           strstr(col_str(r,i,4),"laplace_salience("))found=1;
    }
    PQclear(r);
    if(found)p->requested=now();
    return found;
}

int test_live_cancel(const char *db, char **words, int n)
{
    PGconn **conns=calloc((size_t)n*2,sizeof *conns);
    lp_id *ids=calloc((size_t)n,sizeof *ids);
    if(!conns || !ids || n<=0){free(conns);free(ids);return 2;}
    for(int i=0;i<n;i++)if(!lp_text_id(CTX[0],words[i],strlen(words[i]),ids+i)){
        free(conns);free(ids);return 2;
    }
    db_connect_many(db,2*n,conns);
    int failed=0;
    #pragma omp parallel for num_threads(n) reduction(+:failed)
    for(int i=0;i<n;i++){
        PGconn *pg=conns[i];
        CancelProbe c={.target=pg,.observer=conns[i+n],.pid=PQbackendPID(pg)};
        if(!db_read_begin(pg,NULL)){failed++;continue;}
        Args a={0};
        arg_ids(&a,ids+i,1);arg_null(&a);
        char error[512]={0};
        db_contract_cancel_hook(pg,active_salience,&c);
        PGresult *r=db_call_try(pg,LP_SQL_SALIENCE,&a,error,sizeof error);
        db_contract_cancel_hook(pg,NULL,NULL);
        args_free(&a);
        int interrupted=c.requested>0 && !r && !strcmp(error,"request cancelled") &&
            PQtransactionStatus(pg)==PQTRANS_INERROR;
        PQclear(r);
        int idle=db_read_end(pg) && PQtransactionStatus(pg)==PQTRANS_IDLE;
        double elapsed=c.requested>0 ? now()-c.requested : -1;
        int rows=0;
        if(!db_read_begin(pg,NULL)){failed++;continue;}
        LpSalienceRow *df=salience_df_of(pg,ids+i,1,&rows);
        int reused=rows==1 && df && df->df>0 && PQbackendPID(pg)==c.pid;
        free(df);
        reused=reused && db_read_end(pg) && PQtransactionStatus(pg)==PQTRANS_IDLE;
        printf("pid=%d threads=%d active=%d interrupted=%d idle=%d reused=%d cancel_ms=%.3f error=%s\n",
            c.pid,omp_get_num_threads(),c.requested>0,interrupted,idle,reused,elapsed*1000,error);
        if(!interrupted || !idle || !reused || elapsed>=2.0 || omp_get_num_threads()!=n)failed++;
    }
    for(int i=0;i<2*n;i++)PQfinish(conns[i]);
    free(conns);free(ids);
    return failed?1:0;
}
