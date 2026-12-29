/* Source and declarations are independent ordered spans. Read every selected
 * component in one frontier before walking the shared Native realizer. */
#include "engine_abi_reads.h"
#include "core/engine.h"
#include "db/reader.h"
#include <stdlib.h>
#include <stdio.h>

_Static_assert(sizeof(LpEngineDeclaration)==96 && offsetof(LpEngineDeclaration,kind_text)==48 &&
               offsetof(LpEngineDeclaration,kind_bytes)==72,"declaration ABI");
_Static_assert(sizeof(LpEngineCodeFile)==56 && offsetof(LpEngineCodeFile,declarations)==40 &&
               offsetof(LpEngineCodeFile,ordinal)==48,"file ABI");

typedef struct {
    const lp_id *files,*declaration;
    int n,include_text,count;
    LpEngineCodeFile *page;
} SymbolRead;

void lp_engine_code_symbols_free(LpEngineCodeFile *page,int32_t n){
    for(int i=0;page && i<n;i++){
        LpEngineCodeFile *f=page+i;
        for(int k=0;f->declarations && k<f->count;k++){
            LpEngineDeclaration *d=f->declarations+k;
            free(d->kind_text);free(d->name_text);free(d->source_text);
        }
        free(f->path);lp_free(f->source);free(f->declarations);
    }
    free(page);
}

static bool spans(PGresult *q,SymbolRead *p,Ids *ids){
    int previous=0,parts=0;
    for(int i=0;i<PQntuples(q);i++){
        for(int j=0;j<9;j++){
            if(j==3 || j==4 || j==5 || j==7)continue;
            if(PQgetisnull(q,i,j))return false;
        }
        int ord=col_i32(q,i,0),decl=col_i32(q,i,2),part=col_i32(q,i,6);
        int64_t runs=col_i64(q,i,8);
        if(ord<1 || ord>p->n || ord<previous || !lp_id_eq(col_id(q,i,1),p->files+ord-1))return false;
        if(ord!=previous){
            p->page[p->count++]=(LpEngineCodeFile){.file=p->files[ord-1],.ordinal=ord};
            previous=ord;parts=0;
        }
        LpEngineCodeFile *f=p->page+p->count-1;
        if((decl && decl!=f->count+1) || (part && (!p->include_text || part!=parts+1)) ||
           (part ? runs<1 || runs>UINT32_MAX:runs!=0))return false;
        for(int j=3;j<=5;j++){
            if((!PQgetisnull(q,i,j))!=(decl!=0))return false;
            if(decl)lp_push(ids,*col_id(q,i,j));
        }
        if((!PQgetisnull(q,i,7))!=(part!=0))return false;
        if(decl)f->count++;
        if(part){lp_push(ids,*col_id(q,i,7));parts++;}
    }
    return true;
}

static bool materialize(Reader *r,PGresult *q,LpEngineCodeFile *f,int *row,bool include_text){
    lp_buf b={0};
    if(f->count && !(f->declarations=calloc((size_t)f->count,sizeof *f->declarations)))return false;
    for(;*row<PQntuples(q) && col_i32(q,*row,0)==f->ordinal;(*row)++){
        int i=*row,decl=col_i32(q,i,2);
        if(decl){
            LpEngineDeclaration *d=f->declarations+decl-1;
            d->kind=*col_id(q,i,3);d->name=*col_id(q,i,4);d->source=*col_id(q,i,5);
            d->kind_text=reader_full_text(r,&d->kind,&d->kind_bytes);
            d->name_text=reader_full_text(r,&d->name,&d->name_bytes);
            d->source_text=reader_full_text(r,&d->source,&d->source_bytes);
            if(!d->kind_text || !d->name_text || !d->source_text){lp_buf_free(&b);return false;}
        }
        if(col_i32(q,i,6)){
            size_t n=0,runs=(size_t)col_i64(q,i,8);
            char *s=reader_full_text(r,col_id(q,i,7),&n);
            if(!s || n>(SIZE_MAX-1-b.n)/runs){free(s);lp_buf_free(&b);return false;}
            if(n)for(size_t k=0;k<runs;k++)lp_buf_put(&b,s,n);
            free(s);
        }
    }
    if(include_text){f->source_bytes=b.n;lp_buf_byte(&b,0);f->source=lp_buf_take(&b);}
    return true;
}

static int read_symbols(PGconn *pg,void *data,char *error,size_t capacity){
    SymbolRead *p=data;
    if(!p->n)return 0;
    Args a={0};arg_ids(&a,p->files,(size_t)p->n);arg_bool(&a,p->include_text);arg_id(&a,p->declaration);
    PGresult *q=db_call_try(pg,LP_SQL_CODE_SPANS,&a,error,capacity);
    args_free(&a);
    if(!q)return -1;
    Ids ids={0};
    p->page=calloc((size_t)p->n,sizeof *p->page);
    ReaderFileMeta *meta=calloc((size_t)p->n,sizeof *meta);
    Reader *r=reader_new(pg);reader_error_buffer(r,error,capacity);
    if(!meta || !p->page || !spans(q,p,&ids))snprintf(error,capacity,"Invalid or unavailable code spans");
    if(!*error && !reader_file_meta_many(r,p->files,(size_t)p->n,meta) && !*error)
        snprintf(error,capacity,"Cannot retrieve file paths");
    if(!*error)reader_prefetch(r,ids.v,ids.n,0);
    int row=0;
    for(int i=0;i<p->count && !*error;i++){
        LpEngineCodeFile *f=p->page+i;
        ReaderFileMeta *m=meta+f->ordinal-1;
        f->path=strdup(m->pathname?m->pathname:m->filename?m->filename:"");
        if((!f->path || !materialize(r,q,f,&row,p->include_text)) && !*error)
            snprintf(error,capacity,"Missing source component for input %d",f->ordinal);
    }
    for(int i=0;meta && i<p->n;i++)reader_file_meta_free(meta+i);
    free(meta);reader_free(r);lp_vec_free(&ids);PQclear(q);
    return *error?-1:p->count;
}

int32_t lp_engine_code_symbols(LpEngineHandle *h,const lp_id *files,int32_t n,int32_t include_text,
    const lp_id *declaration,const char *snapshot,const LpEngineAuthorityScope *scope,
    LpEngineCancelled cancel,void *context,LpEngineCodeFile **page,int32_t *count,char *error,size_t capacity){
    if(!page || !count || !error || capacity<2)return 2;
    *page=NULL;*count=0;*error=0;
    if(n<0 || (n && !files) || !declaration || (include_text!=0 && include_text!=1)){
        snprintf(error,capacity,"Invalid code symbols request");return 2;
    }
    SymbolRead p={files,declaration,n,include_text,0,NULL};
    int rc=lp_engine_read_page(h,scope,snapshot,cancel,context,read_symbols,&p,error,capacity);
    if(rc)lp_engine_code_symbols_free(p.page,p.count);
    else{*page=p.page;*count=p.count;}
    return rc;
}
