#include "engine_abi_reads.h"
#include "core/engine.h"
#include "db/reader.h"
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(LpEngineRecord)==40 && offsetof(LpEngineRecord,ordinal)==32,"record ABI");
typedef struct {
    const LpEngineRecordQuery *query;
    LpEngineRecord *rows;
    int count;
} Records;

void lp_engine_records_free(LpEngineRecord *rows,int32_t n){
    if(rows)for(int i=0;i<n;i++)free(rows[i].data);
    free(rows);
}

static int records(PGconn *pg,void *context,char *error,size_t cap){
    Records *r=context;
    const LpEngineRecordQuery *q=r->query;
    Args a={0};
    Reader *reader=NULL;
    PGresult *set=NULL;
    if(q->text){
        reader=reader_new(pg);
        reader_error_buffer(reader,error,cap);
    }
    for(int at=0;at<q->count;){
        int n=q->count-at;
        if(n>DB_ID_WINDOW)n=DB_ID_WINDOW;
        int count=n;
        if(reader){
            reader_prefetch(reader,q->ids+at,(size_t)n,0);
            if(*error)goto fail;
        }else{
            args_reset(&a);
            arg_ids(&a,q->ids+at,(size_t)n);
            set=db_call_try(pg,LP_SQL_PHYSICALITIES,&a,error,cap);
            if(!set)goto fail;
            count=PQntuples(set);
        }
        if(count>INT32_MAX-r->count){snprintf(error,cap,"Record page exceeds ABI capacity");goto fail;}
        if(count){
            LpEngineRecord *page=realloc(r->rows,sizeof *page*(size_t)(r->count+count));
            if(!page){snprintf(error,cap,"Cannot allocate record page");goto fail;}
            r->rows=page;
        }
        for(int i=0;i<count;i++){
            LpEngineRecord *row=r->rows+r->count++;
            *row=(LpEngineRecord){0};
            if(reader){
                row->ordinal=at+i;
                row->id=q->ids[row->ordinal];
                row->data=(uint8_t *)reader_full_text(reader,&row->id,&row->bytes);
                if(!row->data || *error){
                    if(!*error)snprintf(error,cap,"Cannot realize record %d",row->ordinal);
                    goto fail;
                }
            }else{
                int64_t ordinal=col_i64(set,i,3);
                if(ordinal<1 || ordinal>n || PQgetisnull(set,i,1) ||
                   !lp_id_eq(q->ids+at+ordinal-1,col_id(set,i,0))){
                    snprintf(error,cap,"Invalid physicality row");goto fail;
                }
                row->ordinal=at+(int)ordinal-1;
                row->id=q->ids[row->ordinal];
                row->tier=col_i16(set,i,4);
                row->bytes=(size_t)PQgetlength(set,i,1);
                row->data=malloc(row->bytes);
                if(!row->data){snprintf(error,cap,"Cannot allocate binary trajectory");goto fail;}
                memcpy(row->data,PQgetvalue(set,i,1),row->bytes);
            }
        }
        PQclear(set);set=NULL;
        at+=n;
    }
    args_free(&a);
    if(reader)reader_free(reader);
    return r->count;
fail:
    PQclear(set);args_free(&a);
    if(reader)reader_free(reader);
    return -1;
}

int32_t lp_engine_records(LpEngineHandle *h,const LpEngineRecordQuery *q,const char *snapshot,
    const LpEngineAuthorityScope *scope,LpEngineCancelled cancel,void *ctx,
    LpEngineRecord **out,int32_t *count,char *err,size_t cap){
    if(!out || !count || !err || cap<2)return 2;
    *out=NULL;*count=0;*err=0;
    if(!q || !q->ids || q->count<=0 || (q->text!=0 && q->text!=1)){
        snprintf(err,cap,"Invalid record request");return 2;
    }
    Records r={.query=q};
    int rc=lp_engine_read_page(h,scope,snapshot,cancel,ctx,records,&r,err,cap);
    if(rc)lp_engine_records_free(r.rows,r.count);
    else{*out=r.rows;*count=r.count;}
    return rc;
}
