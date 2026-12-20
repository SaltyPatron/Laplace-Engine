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

typedef struct {lp_id id;size_t first,nv;uint64_t mask;uint8_t state,is_tuple;} Ent;
struct Reader {PGconn *pg;Ent *e;size_t n,cap,fetched;lp_idmap *m;lp_vec(lp_realize_child) children;uint64_t trips;const lp_highway *highway;lp_text *text;lp_realizer *walk;
    int (*allow)(void *); void *guard_context; int blocked;
};
void reader_probe_guard(Reader *r,int (*allow)(void *),void *context){
    r->allow=allow; r->guard_context=context;
}
Reader *reader_new(PGconn *pg){if(!T0)T0=lp_tier0_map(NULL);Reader *r=calloc(1,sizeof *r);r->pg=pg;r->highway=lp_highway_map(NULL);r->walk=lp_realizer_new();return r;}
void reader_free(Reader *r){if(!r)return;free(r->e);lp_vec_free(&r->children);lp_idmap_free(r->m);lp_text_free(r->text);lp_realizer_free(r->walk);free(r);}
uint64_t reader_trips(const Reader *r){return r->trips;}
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
static int cached_content(Reader *reader,const lp_id *id){
    if(!lp_highway_contains(reader->highway,id))return 0;
    if(!reader->text)reader->text=lp_text_new(T0);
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
    if(lp_tier0_codepoint(T0,id)>=0)return;
    ent(r,id,1);
}
static size_t fetch(Reader *r){
    if (r->blocked) return 0;
    size_t begin=r->fetched,end=r->n;if(begin==end)return 0;r->fetched=end;
    lp_vec(lp_id) ids={0};Args args={0};
    for(size_t at=begin;at<end;){
        size_t amount=end-at;if(amount>DB_ID_WINDOW)amount=DB_ID_WINDOW;
        ids.n=0;
        for(size_t i=at;i<at+amount;i++){
            if(r->e[i].state || cached_content(r,&r->e[i].id))continue;
            lp_push(&ids,r->e[i].id);r->e[i].state=2;
        }
        if(!ids.n){at+=amount;continue;}
        /* A lookup can require several child levels. Never submit a new
         * window after the owner marks the request incomplete. */
        if (r->allow && !r->allow(r->guard_context)) { r->blocked=1; break; }
        args_reset(&args);arg_ids(&args,ids.v,ids.n);
        PGresult *rows=db_call(r->pg,LP_SQL_PHYSICALITY_BATCH,&args);r->trips++;
        for(int row=0;row<PQntuples(rows);row++){
            Ent *node=ent(r,col_id(rows,row,0),0);if(!node || node->state==1)continue;
            uint64_t m0=(uint64_t)col_i64(rows,row,2);
            node->mask=m0;
            node->is_tuple=(m0 & (UINT64_C(1)<<LP_KIND_TUPLE))!=0;
            lp_path path=col_path(rows,row,1);node->first=r->children.n;node->nv=path.n;node->state=1;
            if(path.n>SIZE_MAX-r->children.n){fputs("reader: child arena overflow\n",stderr);exit(1);}
            lp_vec_reserve(&r->children,r->children.n+path.n);
            for(size_t i=0;i<path.n;i++)
                lp_push(&r->children,((lp_realize_child){lp_path_id(path,i),lp_path_run(path,i),lp_path_said(path,i)}));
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
    if(x->state!=1){out->missing=1;return LP_REALIZE_ABSENT;}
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
    if(!lp_realize_masked(r->walk,T0,id,LP_REALIZE_TEXT,said_skip_mask,read_node,put,out,&result)){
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
void reader_prefetch(Reader *r,const lp_id *ids,size_t count,size_t limit){
    if(!count)return;
    Out out={.limit=limit?limit:SIZE_MAX,.cap=64};out.b=malloc(out.cap);
    for(size_t i=0;i<count;i++)reader_want(r,ids+i);
    for(;;){
        fetch(r);bool pending=false;
        for(size_t i=0;i<count;i++){
            out.n=out.wants=0;expand(r,ids+i,&out);pending|=out.wants!=0;
        }
        if(!pending)break;
    }
    free(out.b);
}
char *reader_full_text(Reader *r,const lp_id *id,size_t *length){
    Out out={.limit=SIZE_MAX};
    reader_want(r,id);
    do{
        fetch(r);out.n=out.wants=0;out.missing=0;expand(r,id,&out);
    }while(out.wants);
    if(out.missing){free(out.b);*length=0;return NULL;}
    *length=out.n;
    out.b=xrealloc(out.b,out.n+1);out.b[out.n]=0;return out.b;
}
char *reader_text_masked(Reader *r,const lp_id *id,size_t limit,uint32_t said_skip_mask){
    Out out={0};out.limit=limit?limit:SIZE_MAX;out.cap=64;out.b=malloc(out.cap);reader_want(r,id);
    for(;;){fetch(r);out.n=out.wants=0;expand_masked(r,id,said_skip_mask,&out);if(!out.wants)break;}
    Ent *x=ent(r,id,0);
    if(!out.n && x && x->state==2){free(out.b);char hex[33];lp_id_hex(id,hex);char *text=malloc(48);snprintf(text,48,"{%s}",hex);return text;}
    if(out.n>=out.limit){
        size_t n=out.n;if(n>out.limit){n=out.limit;while(n>0 && ((uint8_t)out.b[n]&0xC0)==0x80)n--;}
        out.b=xrealloc(out.b,n+8);memcpy(out.b+n,"\xE2\x80\xA6",4);return out.b;
    }
    out.b=xrealloc(out.b,out.n+1);out.b[out.n]=0;return out.b;
}
char *reader_text(Reader *r,const lp_id *id,size_t limit){
    return reader_text_masked(r,id,limit,LP_SAID_SKIP_DEFAULT);
}
void reader_prefetch_closure(Reader *r,const lp_id *ids,size_t count,int max_depth,uint32_t said_skip_mask){
    if(!r || !ids || !count || max_depth<=0)return;
    Ids wave={0},next={0};
    for(size_t i=0;i<count;i++)lp_push(&wave,ids[i]);
    for(int d=0;d<max_depth && wave.n>0;d++){
        reader_prefetch_direct(r,wave.v,wave.n);
        next.n=0;
        for(size_t i=0;i<wave.n;i++){
            Ent *x=ent(r,wave.v+i,0);
            if(!x || x->state!=1)continue;
            for(size_t k=0;k<x->nv;k++){
                const lp_realize_child *ch=r->children.v+x->first+k;
                if(said_skip_mask & (1u << (ch->said & 7u)))continue;
                if(lp_tier0_codepoint(T0,&ch->id)>=0)continue;
                Ent *ce=ent(r,&ch->id,0);
                if(!ce || ce->state==0)lp_push(&next,ch->id);
            }
        }
        wave.n=0;
        if(next.n>0){
            size_t nu=lp_ids_unique(next.v,next.n);
            for(size_t i=0;i<nu;i++)lp_push(&wave,next.v[i]);
        }
    }
    lp_vec_free(&wave);
    lp_vec_free(&next);
}
static Ent *reader_node(Reader *r,const lp_id *id){
    if(lp_tier0_codepoint(T0,id)>=0)return NULL;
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

const lp_realize_child *reader_children(Reader *r,const lp_id *id,size_t *out_n,uint64_t *out_mask){
    if(out_n)*out_n=0;
    if(out_mask)*out_mask=0;
    Ent *x=reader_node(r,id);
    if(!x)return NULL;
    if(out_n)*out_n=x->nv;
    if(out_mask)*out_mask=x->mask;
    return x->nv?r->children.v+x->first:NULL;
}

void reader_file_meta_free(ReaderFileMeta *m){
    if(!m)return;
    free(m->pathname);free(m->filename);free(m->syntax);
    memset(m,0,sizeof *m);
}

int reader_file_meta(Reader *r,const lp_id *id,ReaderFileMeta *out){
    if(!out)return 0;
    memset(out,0,sizeof *out);
    if(!r || !id)return 0;
    size_t nv=0;uint64_t mask=0;
    const lp_realize_child *ch=reader_children(r,id,&nv,&mask);
    if(!ch || nv==0)return 0;
    int meta_idx=-1;
    for(size_t k=0;k<nv;k++){
        if(ch[k].said==LP_SAID_METADATA){meta_idx=(int)k;out->is_file=1;break;}
    }
    if(mask & (UINT64_C(1)<<LP_KIND_FILE))out->is_file=1;
    if(meta_idx<0 && out->is_file)meta_idx=0;
    if(meta_idx<0)return 0;

    if(!r->text)r->text=lp_text_new(T0);
    if(!r->text)return 0;
    lp_id k_pathname,k_filename,k_syntax,k_packaging;
    lp_text_id(r->text,"pathname",8,&k_pathname);
    lp_text_id(r->text,"filename",8,&k_filename);
    lp_text_id(r->text,"syntax",6,&k_syntax);
    lp_text_id(r->text,"packaging",9,&k_packaging);

    lp_id rec_id=ch[meta_idx].id;
    lp_id p_id={0},f_id={0},s_id={0};
    int has_p=0,has_f=0,has_s=0;
    for(int depth=0;depth<4;depth++){
        size_t rnv=0;
        const lp_realize_child *rch=reader_children(r,&rec_id,&rnv,NULL);
        if(!rch || rnv==0)break;
        /* Copy record children locally before fetching KVs (arena may grow). */
        lp_id *rparts=malloc(sizeof(lp_id)*rnv);
        if(!rparts)break;
        for(size_t k=0;k<rnv;k++)rparts[k]=rch[k].id;
        reader_prefetch_direct(r,rparts,rnv);
        int wrapped=0;
        for(size_t k=0;k<rnv;k++){
            size_t knv=0;
            const lp_realize_child *kch=reader_children(r,&rparts[k],&knv,NULL);
            if(!kch || knv!=2 || kch[0].run!=1 || kch[1].run!=1)continue;
            if(lp_id_eq(&kch[0].id,&k_pathname) && !has_p){p_id=kch[1].id;has_p=1;}
            else if(lp_id_eq(&kch[0].id,&k_filename) && !has_f){f_id=kch[1].id;has_f=1;}
            else if(lp_id_eq(&kch[0].id,&k_syntax) && !has_s){s_id=kch[1].id;has_s=1;}
            else if(lp_id_eq(&kch[0].id,&k_packaging)){wrapped=1;}
        }
        lp_id next_rec=rparts[0];
        free(rparts);
        if(wrapped && !has_p && !has_f && !lp_id_eq(&next_rec,&rec_id))rec_id=next_rec;
        else break;
    }
    if(has_p){
        size_t pn=(has_f && lp_id_eq(&p_id,&f_id))?0:reader_parts(r,&p_id,NULL,0);
        if(pn>1){
            lp_id *pp=malloc(sizeof(lp_id)*pn);
            if(pp){
                reader_parts(r,&p_id,pp,pn);
                reader_prefetch(r,pp,pn,1024);
                lp_buf pb={0};
                for(size_t j=0;j<pn;j++){
                    char *seg=reader_text(r,&pp[j],1024);
                    lp_buf_byte(&pb,'/');
                    lp_buf_cstr(&pb,seg);
                    free(seg);
                }
                lp_buf_byte(&pb,0);
                out->pathname=(char *)pb.b;
                free(pp);
            }
        }
        if(!out->pathname)out->pathname=reader_text(r,&p_id,1024);
    }
    if(has_f)out->filename=reader_text(r,&f_id,1024);
    if(has_s)out->syntax=reader_text(r,&s_id,1024);
    return out->is_file || has_p || has_f || has_s;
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
