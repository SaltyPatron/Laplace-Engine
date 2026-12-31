/* Interactive admissions share the recipe reader, source identity, fold and
 * atomic binary publisher. Never enter the command-line ingest coordinator. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "engine_abi_reads.h"
#include "core/engine.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

_Static_assert(sizeof(LpEnginePublication)==64,"publication receipt layout");
typedef struct {
    const char *root,*path,*name,*trust,*lineage,*declared;
    LpEnginePublication *out;
    LpEngineCancelled cancel;
    void *context;
} Admission;

static bool resolve_path(const char *name,char *path){
    if(!name || !*name || strlen(name)>=4096 || !realpath(name,path))return false;
    for(char *p=path;*p;p++)if(*p=='\\')*p='/';
    return true;
}

static int compare_files(const void *a,const void *b){
    return strcmp(((const File *)a)->path,((const File *)b)->path);
}

static int publish(PGconn *pg,void *request,char *error,size_t cap){
    Admission *q=request;
    char root[4096],path[4096];
    struct stat st;
    if(!resolve_path(q->root,root) || stat(root,&st) || !S_ISDIR(st.st_mode) ||
       !resolve_path(q->path,path) || strncmp(root,path,strlen(root)) || path[strlen(root)]!='/'){
        snprintf(error,cap,"Expected a file under the admission root");return 1;
    }
    Source runtime;
    const Source *src=NULL;
    Recipe *recipes=NULL;
    int nr=recipes_load(laplace_recipes(),&recipes);
    for(int i=0;i<nr;i++)if(!strcmp(recipes[i].name,"file"))file_record_stock(&recipes[i]);
    if(q->declared){
        int n=0;
        Source *all=sources_loaded(&n);
        for(int i=0;i<n;i++)if(source_named(all+i,q->declared)){src=all+i;break;}
        char registered[4096];
        if(!src || !resolve_path(src->found,registered) || strcmp(root,registered) ||
           !source_called(src) || source_has_witness_template(src) || src->supersede){
            snprintf(error,cap,"Expected the registered root of a single-witness source");return 1;
        }
    }else if(q->name){
        if(!source_runtime_init(&runtime,q->name,q->trust,q->lineage?q->lineage:q->name,root)){
            snprintf(error,cap,"Invalid runtime witness, lineage, root or trust class");return 1;
        }
        src=&runtime;
    }
    /* Declared source admissions preserve the whole registered directory
     * in the trunk. Reject a partial set, a symlink escape, or a bulk job. */
    os_list entries={0};
    int rc=1,n=0;
    File *files=NULL;
    uint64_t bytes=0;
    if(q->declared && os_list_dir(root,&entries)){
        snprintf(error,cap,"Cannot read declared source");goto done;
    }
    size_t count=q->declared?entries.n:1;
    if(!count || count>lp_db_publish_grain()/sizeof(File) || !(files=calloc(count,sizeof *files))){
        snprintf(error,cap,"Source exceeds interactive admission capacity");goto done;
    }
    bool selected=false;
    for(size_t i=0;i<count;i++){
        char candidate[4096],real[4096];
        const char *input=path;
        if(q->declared){
            if(!strcmp(entries.item[i],".") || !strcmp(entries.item[i],".."))continue;
            if(snprintf(candidate,sizeof candidate,"%s/%s",root,entries.item[i])>=(int)sizeof candidate){
                snprintf(error,cap,"Source member path too long");goto done;
            }
            input=candidate;
        }
        if(!resolve_path(input,real) || strncmp(root,real,strlen(root)) || real[strlen(root)]!='/' ||
           stat(real,&st) || !S_ISREG(st.st_mode)){
            snprintf(error,cap,"Expected regular files within the registered directory");goto done;
        }
        Recipe *r=recipe_for(recipes,nr,real,src);
        if(!r){
            if(q->declared)continue;
            snprintf(error,cap,"No installed recipe covers this input");goto done;
        }
        if(st.st_size<=0 || (uint64_t)st.st_size>lp_db_publish_grain()-bytes){
            snprintf(error,cap,"Empty input or interactive publication byte budget exceeded");goto done;
        }
        bytes+=(uint64_t)st.st_size;
        selected|=!strcmp(path,real);
        files[n]=(File){.path=strdup(real),.recipe=r,.source=src,.trust=src?src->trust:r->trust};
        if(!files[n].path){snprintf(error,cap,"Cannot allocate source path");goto done;}
        n++;
    }
    if(!selected){snprintf(error,cap,"The requested file is outside this recipe selection");goto done;}
    lp_sort(files,(size_t)n,sizeof *files,compare_files);
    table_size(bytes);
    uint64_t read_bytes=0;
    lp_id file_id={0};
    for(int i=0;i<n;i++){
        if(q->cancel && q->cancel(q->context)){snprintf(error,cap,"Admission cancelled");goto done;}
        File *f=files+i;
        f->order=(uint32_t)i;
        decompose_file(lane_context,f);
        if(!f->read_error && f->exact>0 && !f->partial)file_close(f);
        if(!f->has_file || f->partial || f->incomplete || f->invalid || f->read_error || f->exact<=0){
            snprintf(error,cap,"Incomplete recipe reading: %s",f->read_error?f->read_error:f->recipe->name);goto done;
        }
        read_bytes+=f->bytes;
        if(!strcmp(path,f->path))file_id=f->file.id;
    }
    if(read_bytes!=bytes){snprintf(error,cap,"File size changed during admission");goto done;}
    Ref trunk=files[0].file;
    if(src && source_trunk(src,files,n,&trunk)!=1){snprintf(error,cap,"Missing source trunk");goto done;}
    /* Bulk ingestion resolves source names to trunks at merge time. Here
     * the complete trunk is already known before folding the first event. */
    for(int i=0;i<n;i++){
        files[i].source=NULL;
        files[i].file=trunk;
        if(src && src->lineage[0]){
            files[i].lineage=text_ref(lane_context,(const uint8_t *)src->lineage,strlen(src->lineage));
            files[i].has_lineage=1;
        }
    }
    if(q->cancel && q->cancel(q->context)){snprintf(error,cap,"Admission cancelled");goto done;}
    LoadStats stats={0};
    Fold *fold=fold_new();
    fold_events(fold,files,n);
    LoadWitness witness={.id=trunk.id,.trust=files->trust,.lineage=files->lineage.id,.has_lineage=files->has_lineage};
    rc=lp_stage_publish_fast(pg,fold,&witness,src || files->trust!=0,files,n,&stats);
    fold_free(fold);
    if(!rc)*q->out=(LpEnginePublication){file_id,trunk.id,bytes,stats.ent_rows,stats.phy_rows,stats.attestations};
done:
    for(int i=0;i<n;i++){free((void *)files[i].path);free(files[i].ev.e);free(files[i].said);}
    free(files);
    os_list_free(&entries);
    return rc;
}

int32_t lp_engine_witness_file(LpEngineHandle *h,const char *root,const char *path,const char *name,
    const char *trust,const char *lineage,const char *declared,LpEnginePublication *out,
    LpEngineCancelled cancel,void *context,char *error,size_t cap){
    if(!out || !error || cap<2)return 2;
    *out=(LpEnginePublication){0};
    if((declared && name) || (!name && (trust || lineage))){
        snprintf(error,cap,"Conflicting witness selectors");return 2;
    }
    Admission q={root,path,name,trust,lineage,declared,out,cancel,context};
    return lp_engine_write_page(h,cancel,context,publish,&q,false,error,cap);
}

static int forget_one(PGconn *pg,void *request,char *error,size_t cap){
    if(db_ddl_try_maintenance(pg)){
        snprintf(error,cap,"Cannot acquire witness maintenance lock: %s",PQerrorMessage(pg));return 1;
    }
    Args args={0};
    lp_id empty={0};
    arg_ids(&args,request,1);arg_ids(&args,&empty,1);arg_bool(&args,false);arg_null(&args);
    PGresult *result=db_call_try(pg,LP_SQL_FORGET_WITNESSES,&args,error,cap);
    args_free(&args);
    bool ok=result && PQntuples(result)==1 && col_i64(result,0,0)==1;
    PQclear(result);
    /* The lane closes the maintenance connection on error, rolling back. */
    if(!ok){if(!*error)snprintf(error,cap,"Expected exactly one registered witness trunk");return 1;}
    return db_tx_try(pg,LP_SQL_TX_COMMIT,error,cap);
}
int32_t lp_engine_forget_trunk(LpEngineHandle *h,const lp_id *id,LpEngineCancelled cancel,
    void *context,char *error,size_t cap){
    if(!id)return 2;
    return lp_engine_write_page(h,cancel,context,forget_one,(void *)id,true,error,cap);
}
