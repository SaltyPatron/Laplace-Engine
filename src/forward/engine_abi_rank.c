#include "engine_abi_reads.h"
#include "core/engine.h"
#include "laplace/highway.h"
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(LpEngineDivision)==56 && offsetof(LpEngineDivision,entity)==32 &&
    sizeof(LpEngineSalience)==72 && offsetof(LpEngineSalience,ordinal)==64 &&
    sizeof(LpEngineRankQuery)==32 && offsetof(LpEngineRankQuery,count)==24 &&
    sizeof(LpEngineRank)==32 && offsetof(LpEngineRank,coverage)==8,"rank ABI");

void lp_engine_highway_divisions_free(LpEngineDivision *rows,int32_t n){(void)n;free(rows);}
int32_t lp_engine_highway_divisions(const char *name,int32_t limit,int32_t offset,
    LpEngineDivision **out,int32_t *count,char *err,size_t cap){
    if(!out || !count || !err || cap<2)return 2;
    *out=NULL;*count=0;*err=0;
    if(limit<0 || offset<0){snprintf(err,cap,"Invalid division page");return 2;}
    const lp_highway *hw=lp_highway_map(NULL);
    if(!hw){snprintf(err,cap,"Cannot open Highway ROM");return 1;}
    const lp_list *list=name?lp_highway_list(hw,name):NULL;
    if(name && !list){snprintf(err,cap,"Unknown Highway division");return 2;}
    size_t total=list?list->count:hw->nlists;
    if((size_t)offset>=total || !limit)return 0;
    size_t n=total-(size_t)offset;
    if(n>(size_t)limit)n=(size_t)limit;
    LpEngineDivision *rows=calloc(n,sizeof *rows);
    if(!rows){snprintf(err,cap,"Cannot allocate Highway page");return 1;}
    for(size_t i=0;i<n;i++){
        uint32_t at=(uint32_t)offset+(uint32_t)i;
        const lp_list *item=list?list:hw->list+at;
        LpEngineDivision *r=rows+i;
        r->name=item->name;r->description=item->say;r->slots=item->count;r->slot=UINT32_MAX;
        for(size_t b=0;b<hw->nbanks;b++)if(hw->bank[b].list==item){r->bank=hw->bank[b].name;break;}
        if(list){
            const lp_tier0_record *entry=lp_highway_at(hw,list,at);
            if(!entry){free(rows);snprintf(err,cap,"Missing Highway slot");return 1;}
            r->slot=at;r->entity=entry->id;r->identifier=lp_highway_identifier(hw,list,at);
        }
    }
    *out=rows;*count=(int32_t)n;return 0;
}

typedef struct { const LpEngineOccurrenceQuery *q; LpEngineSalience *rows; } Occurrences;

static int read_occurrences(PGconn *pg,void *context,char *err,size_t cap){
    Occurrences *p=context;
    if(!p->q->count)return 0;
    int n=0;
    LpSalienceRow *v=salience_of(pg,p->q->ids,p->q->count,NULL,0,&n);
    if(!v || n!=p->q->count){
        free(v);if(!*err)snprintf(err,cap,"Incomplete salience response");return -1;
    }
    p->rows=calloc((size_t)n,sizeof *p->rows);
    if(!p->rows){free(v);snprintf(err,cap,"Cannot allocate salience rows");return -1;}
    for(int i=0;i<n;i++){
        const LpSalienceRow *x=v+i;
        p->rows[i]=(LpEngineSalience){x->id,x->df,x->total,x->info_bits,x->span_lift,
                                     x->loss_contrast,x->salience,x->ord,x->tier};
    }
    free(v);return n;
}
void lp_engine_salience_free(LpEngineSalience *rows,int32_t n){(void)n;free(rows);}
int32_t lp_engine_salience(LpEngineHandle *h,const LpEngineOccurrenceQuery *q,const char *snapshot,
    const LpEngineAuthorityScope *scope,LpEngineCancelled cancel,void *ctx,
    LpEngineSalience **out,int32_t *count,char *err,size_t cap){
    if(!out || !count || !err || cap<2)return 2;
    *out=NULL;*count=0;*err=0;
    if(!q || q->count<0 || (q->count && !q->ids)){snprintf(err,cap,"Invalid occurrences");return 2;}
    Occurrences p={.q=q};
    int rc=lp_engine_read_page(h,scope,snapshot,cancel,ctx,read_occurrences,&p,err,cap);
    if(rc)free(p.rows);
    else{*out=p.rows;*count=q->count;}
    return rc;
}

typedef struct { Ids ids; lp_vec(double) curve,scalars; } Trajectory;
static bool scalar_curve(Trajectory *t,LpEngineUtf8 input){
    if(input.bytes>SIZE_MAX/(4*sizeof(double)))return false;
    lp_vec_reserve(&t->scalars,4*input.bytes);
    t->scalars.n=lp_text_scalar_curve(T0,(const uint8_t *)input.text,input.bytes,t->scalars.v,input.bytes);
    return t->scalars.n>0;
}
static void segment(void *context,size_t start,size_t length,const lp_ref *value){
    (void)start;(void)length;
    Trajectory *t=context;
    lp_push(&t->ids,value->id);
    double point[4];
    lp_coord_xyzm(&value->c,point);
    for(int i=0;i<4;i++)lp_push(&t->curve,point[i]);
}
static void clear_trajectory(Trajectory *t){
    lp_vec_free(&t->scalars);
    lp_vec_free(&t->curve);
    lp_vec_free(&t->ids);
}
static int rank_order(const void *a,const void *b){
    const LpEngineRank *x=a,*y=b;
    if(x->coverage!=y->coverage)return x->coverage>y->coverage?-1:1;
    if(x->frechet!=y->frechet)return x->frechet<y->frechet?-1:1;
    if(x->bytes!=y->bytes)return x->bytes<y->bytes?-1:1;
    return (x->index>y->index)-(x->index<y->index);
}
typedef struct {
    const LpEngineRankQuery *q;
    LpEngineRank *rows;
    LpEngineCancelled cancel;
    void *ctx;
} Ranking;

/* Coordinates are deterministic consequences of the original bytes. Only
 * information weights require the substrate. Never deduplicate a curve:
 * each observed occurrence can satisfy at most one query occurrence. */
static int rank_documents(PGconn *pg,void *context,char *err,size_t cap){
    Ranking *p=context;
    const LpEngineRankQuery *q=p->q;
    Trajectory query={0},doc={0};
    int n=0,result=-1;
    LpSalienceRow *weights=NULL;
    lp_text_segments(lane_context,q->query.text,q->query.bytes,segment,&query);
    if(!query.ids.n || query.ids.n>INT_MAX || !scalar_curve(&query,q->query)){snprintf(err,cap,"Invalid query length");goto done;}
    /* Only info_bits enter the coverage ratio. An explicit empty testimony
     * scope retains the sequence operator's layout, occurrence and DF rules
     * without expanding every claim to compute an unused loss contrast. */
    weights=salience_with_variants_of(pg,query.ids.v,(int)query.ids.n,NULL,0,1,
                                      NULL,0,NULL,NULL,false,NULL,false,&n);
    if(!weights || (size_t)n!=query.ids.n){if(!*err)snprintf(err,cap,"Incomplete query weights");goto done;}
    double total=0;
    for(int j=0;j<n;j++)total+=weights[j].info_bits;
    p->rows=calloc((size_t)q->count,sizeof *p->rows);
    if(!p->rows){snprintf(err,cap,"Cannot allocate ranking");goto done;}
    for(int i=0;i<q->count;i++){
        if(p->cancel && p->cancel(p->ctx)){snprintf(err,cap,"Ranking cancelled");goto done;}
        LpEngineUtf8 input=q->documents[i];
        LpEngineRank *item=p->rows+i;
        *item=(LpEngineRank){.index=i,.bytes=input.bytes,.frechet=INFINITY};
        if(!input.bytes)continue;
        doc.ids.n=doc.curve.n=0;
        lp_text_segments(lane_context,input.text,input.bytes,segment,&doc);
        lp_idmap *freq=lp_idmap_sized(sizeof(size_t));
        for(size_t j=0;j<doc.ids.n;j++)(*(size_t *)lp_idmap_get(freq,doc.ids.v+j,NULL))++;
        for(int j=0;j<n;j++){
            size_t *left=lp_idmap_lookup(freq,query.ids.v+j);
            if(!left || !*left)continue;
            (*left)--;item->shared++;
            item->coverage+=weights[j].info_bits;
        }
        lp_idmap_free(freq);
        if(total>0)item->coverage/=total;
        if(doc.ids.n){
            if(!scalar_curve(&doc,input)){snprintf(err,cap,"Invalid document scalars");goto done;}
            /* The query may occur anywhere within the document. Preserve the
             * original scalar trajectory even when the entire identifier is
             * a single segment, and measure ordered segments at their own tier. */
            double scalar=lp_frechet4_sub(query.scalars.v,query.scalars.n,doc.scalars.v,doc.scalars.n,NULL,NULL);
            if(!isfinite(scalar) || scalar<0){snprintf(err,cap,"Cannot compare scalars");goto done;}
            item->frechet=scalar;
            if(query.ids.n>1 && doc.ids.n>1){
                double word=lp_frechet4_sub(query.curve.v,query.ids.n,doc.curve.v,doc.ids.n,NULL,NULL);
                if(!isfinite(word) || word<0){snprintf(err,cap,"Cannot compare segments");goto done;}
                item->frechet=(scalar+word)/2;
            }
            if(!isfinite(item->frechet) || item->frechet<0){
                snprintf(err,cap,"Cannot compare document trajectory");goto done;
            }
        }
    }
    lp_sort(p->rows,(size_t)q->count,sizeof *p->rows,rank_order);
    result=q->limit;
done:
    free(weights);
    clear_trajectory(&doc);clear_trajectory(&query);
    return result;
}
/* Display the weighted overlap and reciprocal form distance. The stable
 * ranking itself remains lexicographic, with evidence ahead of geometry. */
double lp_engine_rank_score(double coverage,double frechet){
    return coverage+(isfinite(frechet) && frechet>=0 ? 1.0/(1.0+frechet) : 0.0);
}
void lp_engine_rerank_free(LpEngineRank *rows,int32_t n){(void)n;free(rows);}
int32_t lp_engine_rerank(LpEngineHandle *h,const LpEngineRankQuery *q,const char *snapshot,
    const LpEngineAuthorityScope *scope,LpEngineCancelled cancel,void *ctx,
    LpEngineRank **out,int32_t *count,char *err,size_t cap){
    if(!out || !count || !err || cap<2)return 2;
    *out=NULL;*count=0;*err=0;
    if(!q || !q->query.text || !q->query.bytes || !q->documents || q->limit<=0 || q->limit>q->count){
        snprintf(err,cap,"Invalid query, document list or output size");return 2;
    }
    for(int i=0;i<q->count;i++)if(!q->documents[i].text && q->documents[i].bytes){
        snprintf(err,cap,"Missing document bytes");return 2;
    }
    Ranking p={.q=q,.cancel=cancel,.ctx=ctx};
    int rc=lp_engine_read_page(h,scope,snapshot,cancel,ctx,rank_documents,&p,err,cap);
    if(rc)free(p.rows);
    else{*out=p.rows;*count=q->limit;}
    return rc;
}
