/* In-process catalog reads. Reports have request-local streams so concurrent
 * tools cannot interleave output or direct diagnostics into the wire format. */
#include "engine_abi_reads.h"
#include "core/op.h"
#include "query.h"
#include "laplace/os.h"
#include <stdlib.h>
#include <string.h>

typedef int (*Read)(PGconn *,FILE *,int,char **);
typedef struct {
    LpEngineQuery *queries;
    int count;
    LpEngineCancelled cancelled;
    void *context;
} Batch;

void lp_engine_description_free(char *text){free(text);}
int32_t lp_engine_describe(char **text,size_t *bytes){
    if(!text || !bytes)return 2;
    *text=NULL;*bytes=0;
    FILE *stream=os_tmpfile();
    if(!stream)return 1;
    op_describe(stream);
    bool ok=lp_engine_read_channel(stream,text,bytes);
    fclose(stream);
    if(!ok){free(*text);*text=NULL;*bytes=0;}
    return ok?0:1;
}

void lp_engine_queries_free(LpEngineQuery *queries,int32_t n){
    for(int i=0;queries && i<n;i++){
        free(queries[i].text);
        queries[i].text=NULL;
        queries[i].bytes=0;
    }
}

static Read operation(const LpEngineQuery *q){
    if(q->count<2 || !q->tokens)return NULL;
    bool options=true;
    for(int j=0;j<q->count;j++){
        const char *t=q->tokens[j];
        if(!t)return NULL;
        if(!strcmp(t,"--"))options=false;
        if(options && (!strcmp(t,"-d") || !strcmp(t,"--firmware") || !strcmp(t,"--times")))return NULL;
    }
    const char *name=q->tokens[0];
    if(!strcmp(name,"text"))return lp_query_text;
    if(!strcmp(name,"hop"))return lp_query_hop;
    if(!strcmp(name,"translate"))return lp_query_translate;
    if(!strcmp(name,"degrees"))return lp_query_degrees;
    if(!strcmp(name,"pull"))return lp_query_pull;
    return NULL;
}

static int reports(PGconn *pg,void *data,char *error,size_t capacity){
    Batch *batch=data;
    for(int i=0;i<batch->count;i++){
        if(batch->cancelled && batch->cancelled(batch->context))return -1;
        LpEngineQuery *q=batch->queries+i;
        Read read=operation(q);
        if(!read){snprintf(error,capacity,"Unsupported read at ordinal %d",i);return -1;}
        FILE *stream=os_tmpfile();
        if(!stream){snprintf(error,capacity,"Cannot open private report channel");return -1;}
        int rc=read(pg,stream,q->count,(char **)q->tokens);
        bool ok=!rc && !*error && lp_engine_read_channel(stream,&q->text,&q->bytes);
        fclose(stream);
        if(!ok){
            if(!*error)snprintf(error,capacity,"Read at ordinal %d failed (status %d)",i,rc);
            return -1;
        }
    }
    return batch->count;
}

int32_t lp_engine_query_batch(LpEngineHandle *h,LpEngineQuery *queries,int32_t n,
    LpEngineCancelled cancel,void *context,char *error,size_t capacity){
    if(!error || capacity<2 || n<0 || (n && !queries))return 2;
    *error=0;
    if(!n)return 0;
    for(int i=0;i<n;i++){queries[i].text=NULL;queries[i].bytes=0;}
    Batch batch={queries,n,cancel,context};
    int rc=lp_engine_read_page(h,NULL,NULL,cancel,context,reports,&batch,error,capacity);
    if(rc)lp_engine_queries_free(queries,n);
    return rc;
}
