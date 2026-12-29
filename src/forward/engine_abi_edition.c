#include "engine_abi_reads.h"
#include "core/engine.h"
#include "db/reader.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

_Static_assert(sizeof(LpEngineEditionQuery)==24 && sizeof(LpEngineEdition)==128 &&
               offsetof(LpEngineEdition,title)==48 && offsetof(LpEngineEdition,project)==88,
               "edition ABI");
typedef struct {
    const LpEngineEditionQuery *query;
    LpEngineEdition *rows;
    int n;
} Editions;

void lp_engine_editions_free(LpEngineEdition *rows,int32_t n){
    if(rows)for(int i=0;i<n;i++)free(rows[i].title.text);
    free(rows);
}

static bool edition_name(const char *name,size_t bytes,const LpEngineEditionQuery *query,
                         LpEngineEdition *out){
    size_t prefix=strlen(query->lineage);
    if(bytes!=prefix+66 || memcmp(name,query->lineage,prefix) ||
       name[prefix]!='/' || name[prefix+33]!='/')return false;
    memcpy(out->project,name+prefix+1,32);
    out->project[32]=0;
    lp_id project;
    return id_parse(out->project,&project) && (!query->project || !strcmp(out->project,query->project)) &&
           id_parse(name+prefix+34,&out->root);
}

/* Resolve registry names first. The label emitted by inventory may have
 * been shortened. It cannot serve as a witness or ownership check. */
static int editions(PGconn *pg,void *context,char *error,size_t cap){
    Editions *p=context;
    const LpEngineEditionQuery *query=p->query;
    lp_id lineage;
    if(!lp_text_id(lane_context,query->lineage,strlen(query->lineage),&lineage)){
        snprintf(error,cap,"Cannot decompose edition lineage");return -1;
    }
    Reader *r=reader_new(pg);
    reader_error_buffer(r,error,cap);
    int result=-1;
    Args a={0};
    Ids ids={0},witnesses={0};
    RegisteredWitness *records=NULL;
    lp_idmap *ownership=lp_idmap_sized(sizeof(int));
    arg_id(&a,&lineage);
    PGresult *rows=db_call_try(pg,LP_SQL_EDITION_TRUNKS,&a,error,cap);
    if(!rows)goto done;
    int n=PQntuples(rows);
    if(!n){result=0;goto done;}
    p->rows=calloc((size_t)n,sizeof *p->rows);
    if(!p->rows){snprintf(error,cap,"Cannot allocate edition registry");goto done;}
    records=reader_witness_records(r,rows);
    if(*error || !records)goto done;
    for(int i=0;i<n;i++){
        if(query->witness && !lp_id_eq(query->witness,&records[i].trunk))continue;
        if(records[i].has_record)lp_push(&ids,records[i].record);
    }
    reader_prefetch(r,ids.v,ids.n,0);
    ids.n=0;
    for(int i=0;i<n && !*error;i++){
        if(query->witness && !lp_id_eq(query->witness,&records[i].trunk))continue;
        if(!records[i].has_record)continue;
        size_t bytes=0;
        char *name=reader_full_text(r,&records[i].record,&bytes);
        LpEngineEdition *row=p->rows+p->n;
        bool selected=name && edition_name(name,bytes,query,row);
        free(name);
        if(!selected)continue;
        row->lineage=lineage;row->witness=records[i].trunk;
        row->trust=col_f64(rows,i,1);
        lp_push(&ids,row->root);lp_push(&witnesses,row->witness);
        *(int *)lp_idmap_get(ownership,&row->witness,NULL)=p->n++;
    }
    if(*error)goto done;
    if(!p->n){result=0;goto done;}
    PQclear(rows);
    args_reset(&a);
    arg_ids(&a,ids.v,ids.n);arg_ids(&a,witnesses.v,witnesses.n);
    rows=db_call_try(pg,LP_SQL_EDITION_SUPPORT,&a,error,cap);
    if(!rows)goto done;
    for(int i=0;i<PQntuples(rows);i++){
        int *index=lp_idmap_lookup(ownership,col_id(rows,i,1));
        if(index && *index>=0 && lp_id_eq(col_id(rows,i,0),&p->rows[*index].root))*index=-1;
    }
    for(int i=0;i<p->n;i++){
        if(*(int *)lp_idmap_at(ownership,(size_t)i)>=0){
            snprintf(error,cap,"Edition root lacks testimony from its registered witness");goto done;
        }
    }
    for(int level=0;level<2;level++){
        reader_prefetch_direct(r,ids.v,ids.n);
        for(size_t i=0;i<ids.n;i++){
            lp_id child;
            if(!reader_parts(r,ids.v+i,&child,1)){
                if(!*error)snprintf(error,cap,"Missing edition header or title");
                goto done;
            }
            ids.v[i]=child;
        }
    }
    reader_prefetch(r,ids.v,ids.n,0);
    for(int i=0;i<p->n;i++){
        LpEngineLabel *title=&p->rows[i].title;
        title->id=ids.v[i];
        title->text=reader_full_text(r,&title->id,&title->bytes);
        if(!title->text){if(!*error)snprintf(error,cap,"Cannot realize edition title");goto done;}
    }
    result=p->n;
done:
    PQclear(rows);args_free(&a);lp_free(records);
    lp_vec_free(&ids);lp_vec_free(&witnesses);lp_idmap_free(ownership);reader_free(r);
    return result;
}

int32_t lp_engine_writer_edition_read(LpEngineHandle *h,const LpEngineEditionQuery *q,const char *snapshot,
    const LpEngineAuthorityScope *scope,LpEngineCancelled cancel,void *ctx,
    LpEngineEdition **out,int32_t *count,char *err,size_t cap){
    if(!out || !count || !err || cap<2)return 2;
    *out=NULL;*count=0;*err=0;
    lp_id project;
    if(!q || !q->lineage || !*q->lineage ||
       (q->project && (strlen(q->project)!=32 || !id_parse(q->project,&project)))){
        snprintf(err,cap,"Invalid edition scope");return 2;
    }
    Editions p={.query=q};
    int rc=lp_engine_read_page(h,scope,snapshot,cancel,ctx,editions,&p,err,cap);
    if(rc)lp_engine_editions_free(p.rows,p.n);
    else{*out=p.rows;*count=p.n;}
    return rc;
}
