/* Typed field evidence. Render only after validating all projected rows.
 * Keep occurrence ordinals and binding order even for repeated seeds. */
#include "engine_abi_reads.h"
#include "core/engine.h"
#include "db/reader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const lp_id *seeds;
    int32_t n, keep, rounds, nearest;
    const char *language;
    LpEngineField *page;
    int rows;
    bool shared;
} FieldRequest;

void lp_engine_response_field_free(LpEngineField *page,int32_t count){
    for(int i=0;page && i<count;i++){
        free(page[i].origins);free(page[i].targets);free(page[i].bindings);
        free(page[i].source_label);free(page[i].target_label);free(page[i].relation_label);
    }
    free(page);
}

/* Only one-dimensional, non-null, fixed-width vectors are accepted. */
static bool vector(const PGresult *q,int row,int col,int width,int32_t *size,void **data){
    const uint8_t *p=(const uint8_t *)PQgetvalue(q,row,col);
    size_t len=(size_t)PQgetlength(q,row,col);
    if(len<12 || lp_be(p+4,4)!=0)return false;
    *data=NULL;
    if(len==12 && lp_be(p,4)==0){*size=0;return true;}
    if(len<20 || lp_be(p,4)!=1 || lp_be(p+16,4)!=1)return false;
    uint32_t n=(uint32_t)lp_be(p+12,4);
    if(n>INT32_MAX || len-20!=(size_t)n*(4+width))return false;
    *size=(int32_t)n;
    if(!n)return true;
    uint8_t *result=calloc(n,(size_t)width);
    if(!result)return false;
    p+=20;
    for(uint32_t i=0;i<n;i++,p+=4+width){
        if(lp_be(p,4)!=(uint32_t)width){free(result);return false;}
        if(width==4)((int32_t *)result)[i]=(int32_t)lp_be(p+4,4);
        else memcpy(result+(size_t)i*width,p+4,(size_t)width);
    }
    *data=result;
    return true;
}

static bool decode(const PGresult *q,int i,LpEngineField *r,lp_idmap *ids){
    const int widths[]={4,4,16,16,2,16,16,8,8,8,8,8,2,8,1};
    for(int j=0;j<15;j++){
        if(PQgetisnull(q,i,j)){
            if(j==0||j==1||j==3||j==4||j==12)return false;
        }else if(PQgetlength(q,i,j)!=widths[j])return false;
    }
    r->round=col_i32(q,i,0);r->occurrence=col_i32(q,i,1);
    r->has_source=!PQgetisnull(q,i,2);
    if(r->has_source){r->source=*col_id(q,i,2);lp_idmap_put(ids,&r->source,NULL);}
    r->target=*col_id(q,i,3);lp_idmap_put(ids,&r->target,NULL);
    r->route=col_i16(q,i,4);
    r->has_claim=!PQgetisnull(q,i,5);
    if(r->has_claim)r->claim=*col_id(q,i,5);
    r->has_relation=!PQgetisnull(q,i,6);
    if(r->has_relation){r->relation=*col_id(q,i,6);lp_idmap_put(ids,&r->relation,NULL);}
    r->rated=!PQgetisnull(q,i,7);
    for(int j=8;j<=11;j++)if(r->rated==PQgetisnull(q,i,j))return false;
    if(r->rated){
        r->rating=col_f64(q,i,7);r->deviation=col_f64(q,i,8);r->volatility=col_f64(q,i,9);
        r->matches=col_i64(q,i,10);r->witnesses=col_i64(q,i,11);
    }
    r->tier=col_i16(q,i,12);
    r->has_distance=!PQgetisnull(q,i,13);
    if(r->has_distance)r->distance=col_f64(q,i,13);
    r->has_direction=!PQgetisnull(q,i,14);
    if(r->has_direction)r->outbound=col_bool(q,i,14);
    void *buf=NULL;
    if(!vector(q,i,15,4,&r->norigins,&buf))return false;
    r->origins=buf;
    if(!vector(q,i,16,4,&r->ntargets,&buf))return false;
    r->targets=buf;
    if(!vector(q,i,17,sizeof(lp_id),&r->nbindings,&buf))return false;
    r->bindings=buf;
    return true;
}

static const size_t FIELD_LABEL_LIMIT = 1024;

static char *field_label(Reader *reader,const lp_id *id,size_t *bytes){
    char *text=reader_preview(reader,id,FIELD_LABEL_LIMIT,bytes);
    if(text)return text;
    text=malloc(33);
    if(text){lp_id_hex(id,text);*bytes=32;}
    return text;
}

static int read_field(PGconn *pg,void *data,char *error,size_t capacity){
    FieldRequest *p=data;
    if(!p->n)return 0;
    Args a={0};
    arg_ids(&a,p->seeds,p->n);
    if(p->keep<0)arg_null(&a);else arg_i32(&a,p->keep);
    if(!p->shared){arg_i32(&a,p->rounds);arg_i32(&a,p->nearest);}
    if(p->language)arg_text(&a,p->language);else arg_null(&a);
    PGresult *q=db_call_try(pg,p->shared ? LP_SQL_SHARED_TARGETS : LP_SQL_RESPONSE_HANDLES,&a,error,capacity);
    args_free(&a);
    if(!q)return -1;
    p->rows=PQntuples(q);
    if(p->rows)p->page=calloc((size_t)p->rows,sizeof *p->page);
    lp_idmap *labels=lp_idmap_new();
    if(PQnfields(q)!=18 || (p->rows && !p->page))snprintf(error,capacity,"Invalid field page or insufficient memory");
    for(int i=0;i<p->rows && !*error;i++)
        if(!decode(q,i,p->page+i,labels))snprintf(error,capacity,"Invalid response field row %d",i+1);
    PQclear(q);
    if(p->rows && !*error){
        tier0_open(NULL);
        Reader *r=reader_new(pg);
        reader_error_buffer(r,error,capacity);
        reader_prefetch(r,lp_idmap_keys(labels),lp_idmap_count(labels),FIELD_LABEL_LIMIT);
        for(int i=0;i<p->rows && !*error;i++){
            LpEngineField *row=p->page+i;
            if(row->has_source)row->source_label=reader_preview(r,&row->source,FIELD_LABEL_LIMIT,&row->source_bytes);
            row->target_label=field_label(r,&row->target,&row->target_bytes);
            if(row->has_relation)row->relation_label=field_label(r,&row->relation,&row->relation_bytes);
            if(!row->target_label || (row->has_relation && !row->relation_label))
                snprintf(error,capacity,"Cannot allocate field labels");
        }
        reader_free(r);
    }
    lp_idmap_free(labels);
    return *error?-1:p->rows;
}

static int32_t field_page(bool shared,LpEngineHandle *h,const lp_id *seeds,int32_t n,int32_t keep,
    int32_t rounds,int32_t nearest,const char *language,const char *snapshot,const LpEngineAuthorityScope *authority,
    LpEngineCancelled cancelled,void *context,LpEngineField **page,int32_t *count,char *error,size_t capacity){
    if(!page || !count || !error || capacity<2)return 2;
    *page=NULL;*count=0;*error=0;
    if(n<0 || (n && !seeds) || keep==0 || keep< -1 || rounds<1 || nearest<0){
        snprintf(error,capacity,"Invalid response field arguments");return 2;
    }
    FieldRequest p={seeds,n,keep,rounds,nearest,language,NULL,0,shared};
    int32_t rc=lp_engine_read_page(h,authority,snapshot,cancelled,context,read_field,&p,error,capacity);
    if(rc)lp_engine_response_field_free(p.page,p.rows);
    else{*page=p.page;*count=p.rows;}
    return rc;
}

int32_t lp_engine_response_field(LpEngineHandle *h,const lp_id *seeds,int32_t n,int32_t keep,
    int32_t rounds,int32_t nearest,const char *language,const char *snapshot,const LpEngineAuthorityScope *authority,
    LpEngineCancelled cancelled,void *context,LpEngineField **page,int32_t *count,char *error,size_t capacity){
    return field_page(false,h,seeds,n,keep,rounds,nearest,language,snapshot,authority,cancelled,context,page,count,error,capacity);
}

int32_t lp_engine_shared_targets(LpEngineHandle *h,const lp_id *seeds,int32_t n,int32_t keep,
    const char *language,const char *snapshot,const LpEngineAuthorityScope *authority,
    LpEngineCancelled cancelled,void *context,LpEngineField **page,int32_t *count,char *error,size_t capacity){
    return field_page(true,h,seeds,n,keep,1,0,language,snapshot,authority,cancelled,context,page,count,error,capacity);
}
