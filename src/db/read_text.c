/* Selected text and parts share an append-only Native node/child arena.
 * Each new frontier is fetched once; the walk back to text is Native's
 * (lp_realize): order, runs, what is no part of text, and the cycle check. */
#include "engine.h"
#include "laplace/highway.h"
#include "laplace/tier0.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {lp_id id;size_t first,nv;lp_mask256 mask;uint8_t state,is_tuple;} Ent;
struct Reader {PGconn *pg;Ent *e;size_t n,cap,fetched;lp_idmap *m;lp_vec(lp_realize_child) children;uint64_t trips;const lp_highway *highway;lp_text *text;lp_realizer *walk;
    int (*allow)(void *); void *guard_context; int blocked;
    uint64_t render_trips;
    const lp_tier0_record *rom;
    ReaderSupply supply;
    ReaderBacking backing;
    Reader *base;
    void *source;
    char *error;
    size_t error_cap;
};
void reader_error_buffer(Reader *r,char *error,size_t capacity){
    r->error=error;
    r->error_cap=capacity;
}
static PGresult *reader_query(Reader *r,LpSqlId id,Args *args){
    if(!r->error)return db_call(r->pg,id,args);
    PGresult *rows=db_call_try(r->pg,id,args,r->error,r->error_cap);
    if(!rows)r->blocked=1;
    return rows;
}
void reader_probe_guard(Reader *r,int (*allow)(void *),void *context){
    r->allow=allow; r->guard_context=context;
}
Reader *reader_new(PGconn *pg){if(!T0)T0=lp_tier0_map(NULL);Reader *r=calloc(1,sizeof *r);r->pg=pg;r->rom=T0;r->highway=lp_highway_map(NULL);r->walk=lp_realizer_new();return r;}
void reader_free(Reader *r){if(!r)return;free(r->e);lp_vec_free(&r->children);lp_idmap_free(r->m);lp_text_free(r->text);lp_realizer_free(r->walk);free(r);}
uint64_t reader_trips(const Reader *r){return r->trips;}
uint64_t reader_render_trips(const Reader *r){return r->render_trips;}
static Ent *ent(Reader *r,const lp_id *id,int add){
    if(!add){int64_t i=lp_idmap_find(r->m,id);return i<0?NULL:r->e+i;}
    if(!r->m)r->m=lp_idmap_new();bool fresh;size_t i=lp_idmap_put(r->m,id,&fresh);if(!fresh)return r->e+i;
    lp_reserve((void **)&r->e,&r->cap,r->n+1,sizeof *r->e);
    Ent *x=r->e+r->n++;*x=(Ent){.id=*id};return x;
}
/* The immutable Highway stores the canonical identifier components, including
 * structured tuples. Native decomposes those bytes into this reader's shared
 * arena. Their content is available even when no database row exists. This
 * never supplies source assertions, occurrence annotations or standing. */
static lp_ref cached_compose(void *context,const lp_ref *children,uint32_t count,uint8_t tier){
    Reader *reader=context;lp_ref value=lp_ref_compose(children,count,tier);
    Ent *node=ent(reader,&value.id,1);
    if(node->state==1)return value;
    node->first=reader->children.n;node->nv=count;node->state=1;
    for(uint32_t i=0;i<count;i++)lp_push(&reader->children,((lp_realize_child){children[i].id,1,0}));
    return value;
}
/* The caller owns the exact input, e.g. a recipe seed. Cache only its
 * deterministic decomposition, never claims, masks or standings. */
lp_ref reader_cache_input(Reader *reader,lp_text *ctx,const uint8_t *input,size_t len){
    return lp_text_decompose(ctx,input,len,cached_compose,reader);
}
static int cached_content(Reader *reader,const lp_id *id){
    if(!lp_highway_contains(reader->highway,id))return 0;
    if(!reader->text)reader->text=lp_text_new(reader->rom);
    if(!reader->text){fputs("reader: cannot open Native text context\n",stderr);exit(1);}
    lp_ref root;
    if(!lp_highway_decompose(reader->highway,reader->text,id,cached_compose,reader,&root,NULL,0,NULL)){
        fputs("reader: Highway components disagree with canonical content\n",stderr);exit(1);
    }
    return 1;
}
/* Queued once; its content comes from the Highway or the database at the next fetch, so the arena a walk reads
 * never grows under it. */
void reader_want(Reader *r,const lp_id *id){
    if(lp_tier0_codepoint(r->rom,id)>=0)return;
    ent(r,id,1);
}
/* A shape projection already has the exact path and mask. Use the same
 * child arena as fetch(), preserving canonical Highway decompositions. */
static void store_path(Reader *r,Ent *node,lp_path path,lp_mask256 mask){
    node->mask=mask;
    node->is_tuple=(mask.w[0] & (UINT64_C(1)<<LP_KIND_TUPLE))!=0;
    node->first=r->children.n;node->nv=path.n;node->state=1;
    if(path.n>SIZE_MAX-r->children.n){fputs("reader: child arena overflow\n",stderr);exit(1);}
    lp_vec_reserve(&r->children,r->children.n+path.n);
    for(size_t i=0;i<path.n;i++)
        lp_push(&r->children,((lp_realize_child){lp_path_id(path,i),lp_path_run(path,i),lp_path_said(path,i)}));
}
int reader_needs_path(Reader *r,const lp_id *id){
    if(!r || r->blocked || lp_tier0_codepoint(r->rom,id)>=0 || lp_highway_contains(r->highway,id))return 0;
    Ent *node=ent(r,id,0);
    return !node || !node->state;
}
void reader_store_path(Reader *r,const lp_id *id,lp_path path,lp_mask256 mask){
    if(reader_needs_path(r,id))store_path(r,ent(r,id,1),path,mask);
}
lp_realize_child *reader_stage_children(Reader *r,const lp_id *id,size_t n){
    Ent *x=ent(r,id,0);
    if(!x || !n || n>SIZE_MAX-r->children.n)return NULL;
    x->first=r->children.n;x->nv=n;x->state=1;
    lp_vec_reserve(&r->children,r->children.n+n);
    r->children.n+=n;
    return r->children.v+x->first;
}
static size_t fetch(Reader *r){
    if (r->blocked) return 0;
    size_t begin=r->fetched,end=r->n;if(begin==end)return 0;r->fetched=end;
    lp_vec(lp_id) ids={0};Args args={0};
    for(size_t at=begin;at<end;){
        size_t amount=end-at;if(amount>DB_ID_WINDOW)amount=DB_ID_WINDOW;
        ids.n=0;
        for(size_t i=at;i<at+amount;i++){
            /* Highway decomposition can grow and move r->e. */
            lp_id id=r->e[i].id;
            if(r->e[i].state || (r->supply && r->supply(r,&id)) || cached_content(r,&id))continue;
            lp_push(&ids,r->e[i].id);r->e[i].state=2;
        }
        if(!ids.n){at+=amount;continue;}
        /* A lookup can require several child levels. Never submit a new
         * window after the owner marks the request incomplete. */
        if (r->allow && !r->allow(r->guard_context)) { r->blocked=1; break; }
        if(r->backing){
            if(!r->base)r->base=r->backing(r->source);
            if(r->base)reader_prefetch_direct(r->base,ids.v,ids.n);
            at+=amount;
            continue;
        }
        args_reset(&args);arg_ids(&args,ids.v,ids.n);
        PGresult *rows=reader_query(r,LP_SQL_PHYSICALITIES,&args);r->trips++;
        if(!rows)break;
        for(int row=0;row<PQntuples(rows);row++){
            Ent *node=ent(r,col_id(rows,row,0),0);if(!node || node->state==1)continue;
            store_path(r,node,col_path(rows,row,1),col_mask256(rows,row,2));
        }
        PQclear(rows);at+=amount;
    }
    args_free(&args);lp_vec_free(&ids);return end-begin;
}
/* One walk's output: bytes up to the limit, and the nodes it found unread (at most limit of them queued). */
typedef struct {Reader *r;char *b;size_t n,cap,limit,wants;int missing;} Out;
static int read_node(void *context,const lp_id *id,lp_realize_node *node){
    Out *out=context;Reader *r=out->r;Ent *x=ent(r,id,0);
    if(r->blocked){out->missing=1;return LP_REALIZE_ABSENT;}
    if(!x){
        if(out->wants>=out->limit)return LP_REALIZE_ABSENT;
        ent(r,id,1);out->wants++;return LP_REALIZE_PENDING;
    }
    if(x->state==0){out->wants++;return LP_REALIZE_PENDING;}
    if(x->state!=1){
        if(r->base && reader_cached_children(r->base,id,&node->child,&node->n) && node->child){
            node->flags=0;
            return LP_REALIZE_KNOWN;
        }
        out->missing=1;return LP_REALIZE_ABSENT;
    }
    node->child=x->nv?r->children.v+x->first:NULL;node->n=x->nv;node->flags=0;
    return LP_REALIZE_KNOWN;
}
static int put(void *context,const uint8_t *bytes,size_t n){
    Out *out=context;
    lp_reserve((void **)&out->b,&out->cap,out->n+n,1);memcpy(out->b+out->n,bytes,n);out->n+=n;
    return out->n>=out->limit;
}
static void expand_masked(Reader *r,const lp_id *id,uint32_t said_skip_mask,Out *out){
    lp_realize_result result;out->r=r;
    if(!lp_realize_masked(r->walk,r->rom,id,LP_REALIZE_TEXT,said_skip_mask,read_node,put,out,&result)){
        if(r->error){
            if(!r->blocked)snprintf(r->error,r->error_cap,"Cannot realize selected path: %s",strerror(errno));
            r->blocked=1;out->missing=1;out->wants=0;return;
        }
        if(errno==ELOOP){char hex[33];lp_id_hex(&result.cycle,hex);fprintf(stderr,"reader: cyclic composition at %s\n",hex);}
        else fputs("reader: cannot realize text\n",stderr);
        exit(1);
    }
}
static void expand(Reader *r,const lp_id *id,Out *out){
    expand_masked(r,id,LP_SAID_SKIP_DEFAULT,out);
}
void reader_prefetch_direct(Reader *r,const lp_id *ids,size_t count){
    if(!r || !ids || !count)return;
    for(size_t i=0;i<count;i++)reader_want(r,ids+i);
    fetch(r);
}
RegisteredWitness *reader_witness_records(Reader *r,const PGresult *rows){
    int n=PQntuples(rows);
    if (!n) return NULL;
    RegisteredWitness *out=lp_zalloc((size_t)n*sizeof *out);
    for (int i=0;i<n;i++){
        out[i].trunk=*col_id(rows,i,0);
        reader_want(r,&out[i].trunk);
    }
    fetch(r);
    /* The registry points at physical vertex zero, irrespective of said.
     * Only text rendering filters occurrence roles. */
    for (int i=0;i<n;i++){
        size_t count=0;
        const lp_realize_child *v=reader_children(r,&out[i].trunk,&count,NULL);
        if(v && count){out[i].record=v[0].id;out[i].has_record=true;}
    }
    return out;
}
void reader_prefetch(Reader *r,const lp_id *ids,size_t count,size_t limit){
    if(!count)return;
    uint64_t before=r->trips;
    Out out={.limit=limit?limit:SIZE_MAX,.cap=64};out.b=malloc(out.cap);
    for(size_t i=0;i<count;i++)reader_want(r,ids+i);
    for(;;){
        fetch(r);bool pending=false;
        for(size_t i=0;i<count;i++){
            out.n=out.wants=0;expand(r,ids+i,&out);pending|=out.wants!=0;
        }
        if(!pending)break;
    }
    r->render_trips+=r->trips-before;
    free(out.b);
}
char *reader_staged_text(const lp_tier0_record *rom,const lp_id *id,size_t *length,
                         ReaderSupply supply,ReaderBacking backing,void *source){
    Reader *r=reader_new(NULL);
    r->rom=rom;r->supply=supply;r->backing=backing;r->source=source;
    char error[256]={0};
    reader_error_buffer(r,error,sizeof error);
    char *result=reader_full_text(r,id,length);
    if(*error)fprintf(stderr,"reader: %s\n",error);
    reader_free(r);
    return result;
}
char *reader_full_text(Reader *r,const lp_id *id,size_t *length){
    return reader_full_text_masked(r,id,length,LP_SAID_SKIP_DEFAULT);
}
char *reader_full_text_masked(Reader *r,const lp_id *id,size_t *length,uint32_t skip){
    uint64_t before=r->trips;
    Out out={.limit=SIZE_MAX};
    reader_want(r,id);
    do{
        fetch(r);out.n=out.wants=0;out.missing=0;expand_masked(r,id,skip,&out);
    }while(out.wants);
    r->render_trips+=r->trips-before;
    if(out.missing){free(out.b);*length=0;return NULL;}
    *length=out.n;
    out.b=xrealloc(out.b,out.n+1);out.b[out.n]=0;return out.b;
}
static char *bounded_text(Reader *r,const lp_id *id,size_t limit,uint32_t said_skip_mask,size_t *length){
    uint64_t before=r->trips;
    Out out={0};out.limit=limit?limit:SIZE_MAX;out.cap=64;out.b=malloc(out.cap);reader_want(r,id);
    for(;;){fetch(r);out.n=out.wants=0;expand_masked(r,id,said_skip_mask,&out);if(!out.wants)break;}
    r->render_trips+=r->trips-before;
    Ent *x=ent(r,id,0);
    if(!out.n && x && x->state==2){free(out.b);char hex[33];lp_id_hex(id,hex);char *text=malloc(48);snprintf(text,48,"{%s}",hex);*length=34;return text;}
    if(out.n>=out.limit){
        size_t n=out.n;if(n>out.limit){n=out.limit;while(n>0 && ((uint8_t)out.b[n]&0xC0)==0x80)n--;}
        out.b=xrealloc(out.b,n+8);memcpy(out.b+n,"\xE2\x80\xA6",4);*length=n+3;return out.b;
    }
    out.b=xrealloc(out.b,out.n+1);out.b[out.n]=0;*length=out.n;return out.b;
}
char *reader_preview(Reader *r,const lp_id *id,size_t limit,size_t *length){
    return bounded_text(r,id,limit,LP_SAID_SKIP_DEFAULT,length);
}
char *reader_text_masked(Reader *r,const lp_id *id,size_t limit,uint32_t said_skip_mask){
    size_t length;
    return bounded_text(r,id,limit,said_skip_mask,&length);
}
char *reader_text(Reader *r,const lp_id *id,size_t limit){
    return reader_text_masked(r,id,limit,LP_SAID_SKIP_DEFAULT);
}
void reader_prefetch_closure(Reader *r,const lp_id *ids,size_t count,int max_depth,uint32_t said_skip_mask){
    if(!r || !ids || !count || max_depth<=0)return;
    Ids wave={0},next={0};
    /* A cached node may have only its direct children loaded. Visit
     * each parent once at its shallowest depth, even on a warm reader. */
    lp_idmap *visited=lp_idmap_new();
    for(size_t i=0;i<count;i++){
        bool fresh;
        lp_idmap_put(visited,ids+i,&fresh);
        if(fresh)lp_push(&wave,ids[i]);
    }
    for(int d=0;d<max_depth && wave.n>0 && !r->blocked;d++){
        reader_prefetch_direct(r,wave.v,wave.n);
        next.n=0;
        for(size_t i=0;i<wave.n;i++){
            Ent *x=ent(r,wave.v+i,0);
            if(!x || x->state!=1)continue;
            for(size_t k=0;k<x->nv;k++){
                const lp_realize_child *ch=r->children.v+x->first+k;
                if(said_skip_mask & (1u << (ch->said & 7u)))continue;
                if(lp_tier0_codepoint(r->rom,&ch->id)>=0)continue;
                bool fresh;
                lp_idmap_put(visited,&ch->id,&fresh);
                if(fresh)lp_push(&next,ch->id);
            }
        }
        Ids swap=wave; wave=next; next=swap;
    }
    lp_idmap_free(visited);
    lp_vec_free(&wave);
    lp_vec_free(&next);
}
static Ent *reader_node(Reader *r,const lp_id *id){
    if(lp_tier0_codepoint(r->rom,id)>=0)return NULL;
    reader_want(r,id);
    Ent *x=ent(r,id,0);
    if(x && !x->state){fetch(r);x=ent(r,id,0);}
    return x && x->state==1 ? x : NULL;
}

/* Tuple kind belongs to the composition. Vertex roles describe its children. */
int reader_is_tuple(Reader *r,const lp_id *id){
    Ent *x=reader_node(r,id);
    return x && x->is_tuple;
}

static const lp_realize_child *child_span(const Reader *r,const Ent *x,size_t *out_n,lp_mask256 *out_mask){
    if(out_n)*out_n=x?x->nv:0;
    if(out_mask)*out_mask=x?x->mask:(lp_mask256){0};
    return x && x->nv?r->children.v+x->first:NULL;
}
const lp_realize_child *reader_children(Reader *r,const lp_id *id,size_t *out_n,lp_mask256 *out_mask){
    return child_span(r,reader_node(r,id),out_n,out_mask);
}
static size_t span_init(const Reader *r,const Ent *x,ReaderSpan *span,lp_mask256 *mask){
    *span=(ReaderSpan){0};
    span->v=child_span(r,x,&span->nv,mask);
    for(size_t i=0;i<span->nv;i++)span->count+=span->v[i].run;
    return span->count;
}
size_t reader_span(Reader *r,const lp_id *id,ReaderSpan *span,lp_mask256 *mask){
    return span_init(r,reader_node(r,id),span,mask);
}
const lp_realize_child *reader_occurrence(ReaderSpan *span,size_t i){
    if(i>=span->count)return NULL;
    if(span->nv==span->count)return span->v+i;
    if(i<span->start)span->start=span->at=0;
    while(i-span->start>=span->v[span->at].run)span->start+=span->v[span->at++].run;
    return span->v+span->at;
}
size_t reader_entry_count(const Reader *r){return r->n;}
int reader_entry(const Reader *r,size_t i,lp_id *id,ReaderSpan *span){
    if(i>=r->n)return 0;
    const Ent *x=r->e+i;
    *id=x->id;
    span_init(r,x->state==1?x:NULL,span,NULL);
    return x->state==1;
}
int reader_cached_children(Reader *r,const lp_id *id,const lp_realize_child **v,size_t *n){
    const Ent *x=ent(r,id,0);
    *v=child_span(r,x && x->state==1 ? x : NULL,n,NULL);
    return (x && x->state!=0) || lp_tier0_codepoint(r->rom,id)>=0;
}

void reader_file_meta_free(ReaderFileMeta *m){
    if(!m)return;
    free(m->pathname);free(m->filename);free(m->syntax);
    memset(m,0,sizeof *m);
}

/* Filename agreement distinguishes a sequence of path components from
 * an ordinary text path. Cache the component IDs before expanding any of
 * them, since expansion can relocate the reader's child arena. */
static char *file_path_text(Reader *r,const lp_id *path,const lp_id *filename){
    if(!filename || lp_id_eq(path,filename)) return reader_text(r,path,0);
    size_t count=0;
    const lp_realize_child *v=reader_children(r,path,&count,NULL);
    size_t last=0,segments=0;
    for(size_t i=0;i<count;i++) if(reader_part_visible(v+i)){last=i;segments++;}
    if(segments<2 || !lp_id_eq(&v[last].id,filename)) return reader_text(r,path,0);
    lp_realize_child *parts=xrealloc(NULL,segments*sizeof *parts);
    for(size_t i=0,k=0;i<count;i++) if(reader_part_visible(v+i))parts[k++]=v[i];
    size_t length=0;
    char *joined=NULL;
    for(size_t i=0;i<segments;i++){
        size_t bytes=0;
        char *text=reader_full_text(r,&parts[i].id,&bytes);
        if(!text){free(joined);free(parts);return NULL;}
        uint32_t runs=parts[i].run?parts[i].run:1;
        if(bytes>=SIZE_MAX-1 || runs>(SIZE_MAX-length-1)/(bytes+1)){
            free(joined); free(text); free(parts);
            if(r->error)snprintf(r->error,r->error_cap,"File path length overflow");
            r->blocked=1;return NULL;
        }
        joined=xrealloc(joined,length+(bytes+1)*runs+1);
        while(runs--){
            if(i || length) joined[length++]='/';
            memcpy(joined+length,text,bytes); length+=bytes;
        }
        free(text);
    }
    joined[length]=0;
    free(parts);
    return joined;
}

/* The PG reader follows the metadata role and actual packaging records.
 * Batch by distinct file, then replay occurrences in request order. Avoid
 * reading source bodies to find names. DB_ID_WINDOW only sizes transport. */
int reader_file_meta_many(Reader *r, const lp_id *ids, size_t n, ReaderFileMeta *out){
    if (!n) return 1;
    if (!out) return 0;
    memset(out, 0, n * sizeof *out);
    if (!r || !r->pg || !ids || r->blocked) return 0;
    lp_idmap *distinct = lp_idmap_sized(sizeof(ReaderFileMeta));
    for (size_t i = 0; i < n; i++) {
        bool fresh;
        ReaderFileMeta *m = lp_idmap_get(distinct, ids + i, &fresh);
        if (fresh) memset(m, 0, sizeof *m);
    }
    size_t count = lp_idmap_count(distinct);
    for (size_t start = 0; start < count && !r->blocked;) {
        if (r->allow && !r->allow(r->guard_context)) { r->blocked = 1; break; }
        size_t amount = count - start;
        if (amount > DB_ID_WINDOW) amount = DB_ID_WINDOW;
        Args args = {0};
        arg_ids(&args, lp_idmap_keys(distinct) + start, amount);
        PGresult *rows = reader_query(r, LP_SQL_FILE_METADATA, &args);
        r->trips++;
        if (!rows) { args_free(&args); break; }
        lp_idmap *display=lp_idmap_new();
        if(PQnfields(rows)!=5 || (size_t)PQntuples(rows)!=amount)r->blocked=1;
        for(int row=0;row<PQntuples(rows) && !r->blocked;row++){
            for(int c=0;c<4;c++){
                if(c && PQgetisnull(rows,row,c))continue;
                if(PQgetlength(rows,row,c)!=sizeof(lp_id)){r->blocked=1;break;}
                if(c)lp_idmap_put(display,col_id(rows,row,c),NULL);
            }
            if(PQgetlength(rows,row,4)!=1 || (!r->blocked &&
               !lp_id_eq(col_id(rows,row,0),lp_idmap_key(distinct,start+(size_t)row))))r->blocked=1;
        }
        if(r->blocked && r->error)snprintf(r->error,r->error_cap,"Invalid file metadata result");
        if(!r->blocked)reader_prefetch(r,lp_idmap_keys(display),lp_idmap_count(display),0);
        lp_idmap_free(display);
        for(int row=0;row<PQntuples(rows) && !r->blocked;row++){
            ReaderFileMeta *m=lp_idmap_at(distinct,start+(size_t)row);
            const lp_id *filename=PQgetisnull(rows,row,2)?NULL:col_id(rows,row,2);
            if(!PQgetisnull(rows,row,1)) m->pathname=file_path_text(r,col_id(rows,row,1),filename);
            if(filename) m->filename=reader_text(r,filename,0);
            if(!PQgetisnull(rows,row,3)) m->syntax=reader_text(r,col_id(rows,row,3),0);
            m->is_file=col_bool(rows,row,4);
        }
        PQclear(rows);
        args_free(&args);
        start += amount;
    }
    if (!r->blocked) {
        for (size_t i = 0; i < n; i++) {
            const ReaderFileMeta *m = lp_idmap_lookup(distinct, ids + i);
            out[i].is_file = m->is_file;
            if (m->pathname) out[i].pathname = strdup(m->pathname);
            if (m->filename) out[i].filename = strdup(m->filename);
            if (m->syntax) out[i].syntax = strdup(m->syntax);
        }
    }
    for (size_t i = 0; i < count; i++) reader_file_meta_free(lp_idmap_at(distinct, i));
    lp_idmap_free(distinct);
    return !r->blocked;
}

int reader_file_meta(Reader *r, const lp_id *id, ReaderFileMeta *out){
    return reader_file_meta_many(r,id,1,out) && (out->is_file || out->pathname || out->filename || out->syntax);
}

int reader_field(Reader *r,const lp_id *id,size_t arity,size_t ordinal,lp_id *out){
    if (!out || ordinal>=arity) return 0;
    size_t nv=0,n=0;
    const lp_realize_child *v=reader_children(r,id,&nv,NULL);
    lp_id value={0};
    for (size_t i=0;i<nv;i++){
        if (!reader_part_visible(v+i)) continue;
        if (v[i].run>arity-n) return 0;
        if (n<=ordinal && ordinal-n<v[i].run) value=v[i].id;
        n+=v[i].run;
    }
    if (n!=arity) return 0;
    *out=value;
    return 1;
}

/* Exclude claims and voices as lp_realize does for text. */
size_t reader_parts(Reader *r,const lp_id *id,lp_id *out,size_t cap){
    if(!out && cap)return 0;
    Ent *x=reader_node(r,id);if(!x)return 0;
    size_t n=0;
    for(size_t i=0;i<x->nv && (!out || n<cap);i++){
        lp_realize_child *child=r->children.v+x->first+i;
        if(!reader_part_visible(child))continue;
        size_t amount=child->run;
        if(!out){n+=amount;continue;}
        if(amount>cap-n)amount=cap-n;
        for(size_t j=0;j<amount;j++)out[n++]=child->id;
    }
    return n;
}
