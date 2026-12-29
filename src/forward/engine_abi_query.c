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

typedef struct {const char *path;char **json;size_t *bytes;} Inspection;
static int inspect_profile(PGconn *unused,void *request,char *error,size_t cap){
    (void)unused;
    Inspection *q=request;
    Firmware *fw=calloc(1,sizeof *fw);
    if(!fw){snprintf(error,cap,"Cannot allocate firmware image");return -1;}
    int rc=firmware_load_checked(q->path,FW_PULL,fw,error,cap);
    if(!rc){
        FILE *out=os_tmpfile();
        if(!out || firmware_report(out,fw,FW_PULL,"pull",1) || ferror(out) ||
           !lp_engine_read_channel(out,q->json,q->bytes)){
            snprintf(error,cap,"Cannot serialize resolved firmware");rc=1;
        }
        if(out)fclose(out);
    }
    free(fw);
    return rc?-1:0;
}
int32_t lp_engine_firmware_info(LpEngineHandle *h,const char *path,char **json,size_t *bytes,
    LpEngineCancelled cancel,void *context,char *error,size_t cap){
    if(!json || !bytes || !error || cap<2)return 2;
    *json=NULL;*bytes=0;*error=0;
    if(!path || !*path){snprintf(error,cap,"Missing firmware path");return 2;}
    Inspection q={path,json,bytes};
    int rc=lp_engine_local_page(h,cancel,context,inspect_profile,&q,error,cap);
    if(rc){free(*json);*json=NULL;*bytes=0;}
    return rc;
}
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
    if(q->count<1 || !q->tokens || !q->tokens[0])return NULL;
    /* Read tools cannot choose a file, change process configuration or
     * redirect their output. opts() does not consume a -- terminator. */
    static const char *const restricted[]={"-d","-t","-o","--firmware","--times","--routes","--tsv"};
    for(int j=1;j<q->count;j++){
        const char *t=q->tokens[j];
        if(!t)return NULL;
        for(size_t k=0;k<sizeof restricted/sizeof *restricted;k++)
            if(!strcmp(t,restricted[k]))return NULL;
    }
    const char *name=q->tokens[0];
    if(!strcmp(name,"status") || !strcmp(name,"bench")){
        if(q->count==2 && !strcmp(q->tokens[1],"--joins"))return lp_query_joins;
        return q->count==1 && !strcmp(name,"status")?lp_query_status:NULL;
    }
    if(!strcmp(name,"firmware"))return lp_query_firmware;
    if(!strcmp(name,"sources") && q->count==1)return lp_query_sources;
    if(q->count<2)return NULL;
    if((!strcmp(name,"sources") || !strcmp(name,"ingest")) && q->count==2 &&
       !strcmp(q->tokens[1],"--catalog"))return lp_query_sources;
    if(!strcmp(name,"ingest") && !strcmp(q->tokens[1],"--plan") &&
       (q->count==2 || (q->count==3 && *q->tokens[2] && *q->tokens[2]!='-')))return lp_query_plan;
    if(!strcmp(name,"held"))return lp_query_held;
    if(!strcmp(name,"fills"))return lp_query_fills;
    if(!strcmp(name,"pgn"))return lp_query_pgn;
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
        bool ok=(!rc || read==lp_query_plan) && !*error && lp_engine_read_channel(stream,&q->text,&q->bytes);
        if(rc && ok){
            snprintf(error,capacity,"Plan failed (%d): %s",rc,q->text);
            ok=false;
        }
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
    bool local=true;
    for(int i=0;i<n;i++){
        Read read=operation(queries+i);
        if(!read){snprintf(error,capacity,"Unsupported read at ordinal %d",i);return 2;}
        if(read!=lp_query_text && read!=lp_query_firmware && read!=lp_query_plan &&
           !(read==lp_query_sources && queries[i].count==2))local=false;
    }
    int rc=local?lp_engine_local_page(h,cancel,context,reports,&batch,error,capacity):
        lp_engine_read_page(h,NULL,NULL,cancel,context,reports,&batch,error,capacity);
    if(rc)lp_engine_queries_free(queries,n);
    return rc;
}
