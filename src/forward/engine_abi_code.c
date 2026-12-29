/* The database emits complete score groups. Only paths break ties. Apply
 * the display filter and pagination before realizing excerpt contents. */
#include "engine_abi_reads.h"
#include "core/engine.h"
#include "db/reader.h"
#include <unicode/uchar.h>
#include <stdlib.h>
#include <stdio.h>

_Static_assert(sizeof(LpEngineCodeHit)==96 && offsetof(LpEngineCodeHit,path)==64 &&
               offsetof(LpEngineCodeHit,tier)==88,"code search ABI");

typedef struct {
    lp_id *terms;
    int n,limit,skip,preview,count;
    const char *filter;
    LpEngineCodeHit *page;
} Search;

void lp_engine_code_search_free(LpEngineCodeHit *hits,int32_t n){
    for(int i=0;hits && i<n;i++){
        free(hits[i].path);free(hits[i].snippet);
    }
    free(hits);
}

static bool matches_path(const char *path,const char *filter){
    if(!filter || !*filter)return true;
    const uint8_t *p=(const uint8_t *)path,*f=(const uint8_t *)filter;
    size_t n=strlen(path),m=strlen(filter);
    for(size_t start=0;start<n;){
        uint32_t a,b;
        size_t i=start,j=0;
        while(j<m && lp_utf8_next(p,n,&i,&a) && lp_utf8_next(f,m,&j,&b)){
            if(u_foldCase((UChar32)a,U_FOLD_CASE_DEFAULT)!=u_foldCase((UChar32)b,U_FOLD_CASE_DEFAULT))break;
            if(j==m)return true;
        }
        if(!lp_utf8_next(p,n,&start,&a))break;
    }
    return false;
}

static int order_hits(const void *a,const void *b){
    const LpEngineCodeHit *x=a,*y=b;
    int keys=__builtin_popcountll((uint64_t)y->matched_keys)-__builtin_popcountll((uint64_t)x->matched_keys);
    if(keys)return keys;
    if(x->total_hits!=y->total_hits)return x->total_hits>y->total_hits?-1:1;
    int order=strcmp(x->path,y->path);
    return order?order:lp_id_cmp(&x->file,&y->file);
}

static bool consume_group(Reader *r,PGresult *q,Search *s){
    int n=PQntuples(q);
    lp_id *files=calloc((size_t)n,sizeof *files);
    ReaderFileMeta *meta=calloc((size_t)n,sizeof *meta);
    LpEngineCodeHit *hits=calloc((size_t)n,sizeof *hits);
    bool ok=false;
    if(!files || !meta || !hits)goto done;
    for(int i=0;i<n;i++){
        for(int j=0;j<6;j++)if(PQgetisnull(q,i,j))goto done;
        files[i]=*col_id(q,i,0);
    }
    if(!reader_file_meta_many(r,files,(size_t)n,meta))goto done;
    int kept=0;
    for(int i=0;i<n;i++){
        const char *path=meta[i].pathname?meta[i].pathname:meta[i].filename?meta[i].filename:"";
        if(!matches_path(path,s->filter))continue;
        LpEngineCodeHit *hit=hits+kept++;
        *hit=(LpEngineCodeHit){.file=files[i],.unit=*col_id(q,i,1),.tier=col_i16(q,i,2),
            .matched_keys=col_i64(q,i,3),.total_hits=col_i64(q,i,4),.excerpt=*col_id(q,i,5),
            .path=strdup(path)};
        if(!hit->path)goto done;
    }
    if(kept>1)qsort(hits,(size_t)kept,sizeof *hits,order_hits);
    for(int i=0;i<kept && s->count<s->limit;i++){
        if(s->skip){s->skip--;continue;}
        s->page[s->count++]=hits[i];
        hits[i].path=NULL;
    }
    ok=true;
done:
    for(int i=0;meta && i<n;i++)reader_file_meta_free(meta+i);
    lp_engine_code_search_free(hits,n);
    free(meta);free(files);
    return ok;
}

static bool snippets(Reader *r,Search *s){
    if(!s->count)return true;
    Ids wanted={0};
    for(int i=0;i<s->count;i++)lp_push(&wanted,s->page[i].excerpt);
    reader_prefetch(r,wanted.v,wanted.n,0);
    lp_vec_free(&wanted);
    size_t preview=(size_t)s->preview;
    char *keys[64]={0};
    bool prefetched=false;
    bool ok=true;
    for(int i=0;ok && i<s->count;i++){
        LpEngineCodeHit *h=s->page+i;
        size_t n=0;
        char *text=reader_full_text(r,&h->excerpt,&n);
        if(!text){ok=false;break;}
        h->snippet=text;h->snippet_bytes=n;
        if(n<=preview)continue;
        if(!prefetched){reader_prefetch(r,s->terms,(size_t)s->n,0);prefetched=true;}
        size_t start=0;
        const char *first=NULL;
        for(int k=0;k<s->n;k++){
            if(!((uint64_t)h->matched_keys & (UINT64_C(1)<<k)))continue;
            size_t len;
            if(!keys[k])keys[k]=reader_full_text(r,s->terms+k,&len);
            if(!keys[k] || !keys[k][0])continue;
            const char *p=strstr(text,keys[k]);
            if(!p || (first && p>=first))continue;
            first=p;len=strlen(keys[k]);
            size_t pad=preview>len?(preview-len)/2:0;
            start=(size_t)(p-text)>pad?(size_t)(p-text)-pad:0;
        }
        while(start<n && ((uint8_t)text[start]&0xc0)==0x80)start++;
        size_t bytes=lp_utf8_truncate(text+start,n-start,preview);
        memmove(text,text+start,bytes);
        text[bytes]=0;h->snippet_bytes=bytes;
    }
    for(int k=0;k<s->n;k++)free(keys[k]);
    return ok;
}

static int read_search(PGconn *pg,void *data,char *error,size_t capacity){
    Search *s=data;
    if(!s->limit || !s->n)return 0;
    s->page=calloc((size_t)s->limit,sizeof *s->page);
    if(!s->page){snprintf(error,capacity,"Cannot allocate code search page");return -1;}
    Reader *r=reader_new(pg);
    reader_error_buffer(r,error,capacity);
    int off=0;
    int chunk=(s->filter && *s->filter) ? 4096 : 0;
    while(s->count<s->limit && !*error){
        int need=s->limit-s->count+s->skip;
        int fetch=need;
        if(chunk && fetch<chunk)fetch=chunk;
        Args a={0};arg_ids(&a,s->terms,(size_t)s->n);arg_i32(&a,fetch);arg_i32(&a,off);
        PGresult *q=db_call_try(pg,LP_SQL_CODE_HANDLES,&a,error,capacity);
        args_free(&a);
        if(!q){if(!*error)snprintf(error,capacity,"Cannot read code candidates");break;}
        int n=PQntuples(q);
        if(n && (n>INT32_MAX-off || !consume_group(r,q,s)) && !*error)
            snprintf(error,capacity,"Invalid code hit or path");
        PQclear(q);
        if(n<fetch || *error)break;
        off+=n;
        if(chunk && chunk<65536)chunk*=4;
    }
    if(!*error && !snippets(r,s) && !*error)snprintf(error,capacity,"Missing selected code excerpt");
    reader_free(r);
    return *error?-1:s->count;
}

int32_t lp_engine_code_search(LpEngineHandle *h,const lp_id *terms,int32_t n,const char *filter,
    int32_t limit,int32_t offset,int32_t preview,const char *snapshot,const LpEngineAuthorityScope *scope,
    LpEngineCancelled cancel,void *context,LpEngineCodeHit **page,int32_t *count,char *error,size_t capacity){
    if(!page || !count || !error || capacity<2)return 2;
    *page=NULL;*count=0;*error=0;
    if(n<0 || (n && !terms) || limit<0 || offset<0 || offset>INT32_MAX-limit || preview<=0){
        snprintf(error,capacity,"Invalid code search arguments");return 2;
    }
    lp_id *ids=n?malloc((size_t)n*sizeof *ids):NULL;
    if(n && !ids){snprintf(error,capacity,"Cannot allocate search keys");return 1;}
    if(n)memcpy(ids,terms,(size_t)n*sizeof *ids);
    n=(int)lp_ids_unique(ids,(size_t)n);
    if(n>64){free(ids);snprintf(error,capacity,"Code key mask exceeds 64 distinct IDs");return 2;}
    Search s={.terms=ids,.n=n,.limit=limit,.skip=offset,.preview=preview,.filter=filter};
    int rc=lp_engine_read_page(h,scope,snapshot,cancel,context,read_search,&s,error,capacity);
    if(rc)lp_engine_code_search_free(s.page,s.count);
    else{*page=s.page;*count=s.count;}
    free(ids);
    return rc;
}
