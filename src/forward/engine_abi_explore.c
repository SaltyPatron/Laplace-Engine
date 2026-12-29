/* All graph and roster projections finish on the caller's leased snapshot.
 * The operator owns order, truncation, direction and eligibility. */
#include "engine_abi_reads.h"
#include "core/engine.h"
#include "db/reader.h"
#include <stdio.h>
#include <stdlib.h>

_Static_assert(sizeof(LpEngineLabel)==32 && sizeof(LpEngineEdge)==240 &&
    offsetof(LpEngineEdge,mask)==128 && offsetof(LpEngineEdge,hops)==224 &&
    offsetof(LpEngineEdge,tier)==232,"Edge ABI");
_Static_assert(sizeof(LpEngineLeaderQuery)==48 && sizeof(LpEngineWalkQuery)==56 &&
    sizeof(LpEngineWebQuery)==72 && sizeof(LpEngineRosterQuery)==72 &&
    sizeof(LpEnginePlayer)==136 && offsetof(LpEnginePlayer,games)==112,"Explorer ABI");

typedef struct {
    const void *query;
    LpEngineEdge *edges;
    LpEnginePlayer *players;
    int n;
} Selection;

void lp_engine_edges_free(LpEngineEdge *p,int32_t n){
    for(int i=0;p && i<n;i++){
        free(p[i].source.text);free(p[i].relation.text);
        free(p[i].target.text);free(p[i].claim.text);
    }
    free(p);
}
void lp_engine_chess_players_free(LpEnginePlayer *p,int32_t n){
    for(int i=0;p && i<n;i++){
        free(p[i].name.text);free(p[i].digits.text);free(p[i].title.text);
    }
    free(p);
}

typedef struct { lp_vec(LpEngineLabel *) fields; Ids ids; } Display;
static void select_label(Display *d,LpEngineLabel *out,lp_id id){
    out->id=id;
    lp_push(&d->fields,out);
    lp_push(&d->ids,id);
}
static void display(Reader *r,Display *d,char *error,size_t capacity){
    reader_prefetch(r,d->ids.v,d->ids.n,0);
    for(size_t i=0;i<d->fields.n && !*error;i++){
        LpEngineLabel *field=d->fields.v[i];
        field->text=reader_full_text(r,&field->id,&field->bytes);
        if(!field->text && !*error)snprintf(error,capacity,"Cannot realize selected label %zu",i);
    }
    lp_vec_free(&d->ids);lp_vec_free(&d->fields);
}
_Static_assert(sizeof(LpEngineSenseQuery)==24 && sizeof(LpEngineSense)==168 &&
    offsetof(LpEngineSense,confidence)==144,"Sense ABI");
typedef struct {
    LpEngineHandle *handle;
    const LpEngineSenseQuery *query;
    LpEngineSense *page;
    int n;
} SensePage;

void lp_engine_senses_free(LpEngineSense *page,int32_t n){
    for(int i=0;page && i<n;i++){
        free(page[i].lemma.text);free(page[i].language.text);
        free(page[i].synset.text);free(page[i].gloss.text);
    }
    free(page);
}

static int senses(PGconn *pg,void *data,char *error,size_t capacity){
    SensePage *p=data;
    const LpEngineSenseQuery *req=p->query;
    lp_id link;
    lp_idmap *defs=lp_idmap_new();
    if(lp_engine_read_selectors(p->handle,"s/sense_link",&link,
        req->edition?"s/edition_gloss":"s/sense_gloss",defs,error,capacity)){
        lp_idmap_free(defs);return -1;
    }
    Args args={0};
    arg_id(&args,&req->term);arg_id(&args,&link);
    arg_ids(&args,lp_idmap_keys(defs),lp_idmap_count(defs));arg_i32(&args,req->limit);
    PGresult *q=db_call_try(pg,LP_SQL_SENSE_HANDLES,&args,error,capacity);
    args_free(&args);lp_idmap_free(defs);
    if(!q)return -1;
    p->n=PQntuples(q);
    if(PQnfields(q)!=8 || p->n>req->limit || (p->n && !(p->page=calloc((size_t)p->n,sizeof *p->page))))
        snprintf(error,capacity,"Invalid sense page or insufficient memory");
    Display d={0};
    for(int i=0;i<p->n && !*error;i++){
        for(int j=0;j<8;j++){
            if(j==4 && PQgetisnull(q,i,j))continue;
            if(PQgetlength(q,i,j)!=(j<5?16:8)){snprintf(error,capacity,"Invalid sense row %d field %d",i,j);break;}
        }
        if(*error)break;
        LpEngineSense *s=p->page+i;
        s->sense=*col_id(q,i,0);
        select_label(&d,&s->lemma,*col_id(q,i,1));select_label(&d,&s->language,*col_id(q,i,2));
        select_label(&d,&s->synset,*col_id(q,i,3));
        if(!PQgetisnull(q,i,4))select_label(&d,&s->gloss,*col_id(q,i,4));
        s->confidence=col_f64(q,i,5);s->witnesses=col_i64(q,i,6);s->arity=col_i64(q,i,7);
    }
    PQclear(q);
    if(*error){lp_vec_free(&d.ids);lp_vec_free(&d.fields);return -1;}
    if(p->n){
        tier0_open(NULL);
        Reader *r=reader_new(pg);reader_error_buffer(r,error,capacity);
        display(r,&d,error,capacity);
        reader_free(r);
    }
    return *error?-1:p->n;
}

int32_t lp_engine_lexical_senses(LpEngineHandle *h,const LpEngineSenseQuery *query,const char *snapshot,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancel,void *context,
    LpEngineSense **page,int32_t *count,char *error,size_t capacity){
    if(!page || !count || !error || capacity<2)return 2;
    *page=NULL;*count=0;*error=0;
    if(!query || query->limit<=0 || (unsigned)query->edition>1){
        snprintf(error,capacity,"Invalid sense request");return 2;
    }
    SensePage p={.handle=h,.query=query};
    int rc=lp_engine_read_page(h,authority,snapshot,cancel,context,senses,&p,error,capacity);
    if(rc)lp_engine_senses_free(p.page,p.n);
    else{*page=p.page;*count=p.n;}
    return rc;
}

static bool allocate_edges(Selection *s,int n,char *error,size_t capacity){
    if(n<=0)return false;
    s->edges=calloc((size_t)n,sizeof *s->edges);
    if(!s->edges){snprintf(error,capacity,"Cannot allocate edge page");return false;}
    s->n=n;
    return true;
}

_Static_assert(sizeof(LpEngineBands)==24 && sizeof(LpEngineBandRow)==64 &&
    offsetof(LpEngineBandRow,band)==56,"Band leaderboard ABI");
typedef struct {
    const LpEngineBands *query;
    LpEngineBandRow *page;
    int n;
} BandPage;

void lp_engine_band_leaders_free(LpEngineBandRow *p,int32_t n){
    for(int i=0;p && i<n;i++){
        free(p[i].name);free(p[i].parts);free(p[i].trajectory);
    }
    free(p);
}

/* Preserve the localization, ordered tuples and witness counts of the governed
 * bands. Zero is the consensus band, accepted alongside any named bands. */
static int band_leaders(PGconn *pg,void *data,char *error,size_t capacity){
    BandPage *p=data;
    const LpEngineBands *req=p->query;
    Args args={0};
    arg_i32_array(&args,req->bands,req->count);
    arg_i32(&args,req->per_band);
    if(req->language)arg_text(&args,req->language);else arg_null(&args);
    arg_i32(&args,0);arg_null(&args);arg_bool(&args,false);
    PGresult *q=db_call_try(pg,LP_SQL_BAND_LEADERS,&args,error,capacity);
    args_free(&args);
    if(!q)return -1;
    p->n=PQntuples(q);
    if(PQnfields(q)!=11 || p->n>(int64_t)req->per_band*req->count ||
        (p->n && !(p->page=calloc((size_t)p->n,sizeof *p->page))))
        snprintf(error,capacity,"Invalid band page or insufficient memory");
    for(int i=0;i<p->n && !*error;i++){
        if(PQgetlength(q,i,0)!=4 || PQgetisnull(q,i,1) || PQgetlength(q,i,2)!=16 ||
            PQgetisnull(q,i,3) || PQgetlength(q,i,4)!=8 || PQgetlength(q,i,5)!=8){
            snprintf(error,capacity,"Invalid named leaderboard row %d",i);break;
        }
        LpEngineBandRow *row=p->page+i;
        *row=(LpEngineBandRow){.band=col_i32(q,i,0),.claim=*col_id(q,i,2),
            .name=strdup(PQgetvalue(q,i,1)),.parts=strdup(PQgetvalue(q,i,3)),
            .confidence=col_f64(q,i,4),.witnesses=col_i64(q,i,5),.trajectory=strdup(PQgetvalue(q,i,6))};
        if(!row->name || !row->parts || !row->trajectory)snprintf(error,capacity,"Cannot copy band labels");
    }
    PQclear(q);
    return *error?-1:p->n;
}

int32_t lp_engine_band_leaders(LpEngineHandle *h,const LpEngineBands *req,const char *snapshot,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancel,void *context,
    LpEngineBandRow **page,int32_t *count,char *error,size_t capacity){
    if(!page || !count || !error || capacity<2)return 2;
    *page=NULL;*count=0;*error=0;
    if(!req || !req->bands || req->count<=0 || req->per_band<=0){
        snprintf(error,capacity,"Missing bands or invalid page size");return 2;
    }
    BandPage p={.query=req};
    int rc=lp_engine_read_page(h,authority,snapshot,cancel,context,band_leaders,&p,error,capacity);
    if(rc)lp_engine_band_leaders_free(p.page,p.n);
    else{*page=p.page;*count=p.n;}
    return rc;
}

static int leaders(PGconn *pg,void *data,char *error,size_t capacity){
    Selection *s=data;
    const LpEngineLeaderQuery *q=s->query;
    if(q->count<0 || q->limit<0 || (unsigned)q->by_matches>1)return -1;
    LpLeaderRow *rows=q->limit?calloc((size_t)q->limit,sizeof *rows):NULL;
    int n=lp_read_leaders(pg,q->predicates,(size_t)q->count,q->required,q->tier,q->minimum,
        q->limit,q->offset,q->by_matches,rows,error,capacity);
    if(allocate_edges(s,n,error,capacity)){
        Display d={0};
        Reader *r=reader_new(pg);reader_error_buffer(r,error,capacity);
        for(int i=0;i<n;i++){
            LpLeaderRow *x=rows+i;
            LpEngineEdge *e=s->edges+i;
            *e=(LpEngineEdge){.rating=x->rating,.confidence=x->confidence,.matches=x->matches,
                .mask=x->mask,.tier=x->tier,.has_path=x->has_path,.parent=-1};
            select_label(&d,&e->claim,x->claim);
            if(x->has_predicate)select_label(&d,&e->relation,x->predicate);
            if(x->has_parts){select_label(&d,&e->source,x->subject);select_label(&d,&e->target,x->object);}
        }
        display(r,&d,error,capacity);
        reader_free(r);
    }
    free(rows);
    return n;
}

static int graph(PGconn *pg,void *data,char *error,size_t capacity){
    Selection *s=data;
    const LpEngineWalkQuery *q=s->query;
    if(q->nrelations<0 || (unsigned)q->directed>1)return -1;
    LpWalkQuery query={.seed=q->seed,.relations=q->relations,.nrelations=(size_t)q->nrelations,
        .depth=q->depth,.breadth=q->breadth,.limit=q->limit,.directed=q->directed,.hop_tax=q->hop_tax};
    Reader *r=reader_new(pg);reader_error_buffer(r,error,capacity);
    LpWalkRow *rows=NULL;
    int n=lp_read_walk(pg,r,&query,&rows,error,capacity);
    if(allocate_edges(s,n,error,capacity)){
        Display d={0};
        for(int i=0;i<n;i++){
            LpWalkRow *x=rows+i;
            LpEngineEdge *e=s->edges+i;
            *e=(LpEngineEdge){.rating=x->rating,.confidence=x->confidence,.matches=x->matches,
                .mask=x->mask,.has_path=1,.hops=x->hops,.parent=x->parent,.forward=x->forward,
                .cost=x->cost,.witnesses=x->witnesses,.truncated=x->truncated};
            select_label(&d,&e->source,x->predecessor);select_label(&d,&e->target,x->target);
            select_label(&d,&e->claim,x->claim);
            if(x->has_relation)select_label(&d,&e->relation,x->relation);
        }
        display(r,&d,error,capacity);
    }
    lp_free(rows);reader_free(r);
    return n;
}

static int web(PGconn *pg,void *data,char *error,size_t capacity){
    Selection *s=data;
    const LpEngineWebQuery *q=s->query;
    LpWebQuery query={.seed=q->seed,.member=q->member,.trajectory=q->trajectory,.hops=q->hops,
        .fanout=q->fanout,.max_nodes=q->max_nodes,.hop_tax=q->hop_tax};
    Reader *r=reader_new(pg);reader_error_buffer(r,error,capacity);
    LpWebRow *rows=q->max_nodes>1?calloc((size_t)(q->max_nodes-1),sizeof *rows):NULL;
    int n=lp_read_web(pg,r,&query,rows,error,capacity);
    if(allocate_edges(s,n,error,capacity)){
        Display d={0};
        for(int i=0;i<n;i++){
            LpWebRow *x=rows+i;
            LpEngineEdge *e=s->edges+i;
            *e=(LpEngineEdge){.rating=x->rating,.confidence=x->confidence,.matches=x->matches,
                .mask=x->mask,.has_path=1,.hops=x->hop,.parent=-1,.forward=1,.refuted=x->refuted,
                .complete_weight=x->complete_weight,.cost=x->cost,.witnesses=x->witnesses,
                .truncated=x->truncated};
            select_label(&d,&e->source,x->source);select_label(&d,&e->target,x->target);
            select_label(&d,&e->claim,x->claim);select_label(&d,&e->relation,x->relation);
        }
        display(r,&d,error,capacity);
    }
    free(rows);reader_free(r);
    return n;
}

int lp_engine_web_snapshot(PGconn *pg,const LpEngineWebQuery *q,LpEngineEdge **out,int32_t *n,char *err,size_t cap){
    Selection s={.query=q};
    int rc=web(pg,&s,err,cap);
    *out=s.edges;*n=s.n;
    return rc;
}

static int players(PGconn *pg,void *data,char *error,size_t capacity){
    Selection *s=data;
    const LpEngineRosterQuery *q=s->query;
    if(q->nkeys<0 || q->ntiers<0 || q->nbits<0 || q->limit<=0)return -1;
    LpRosterQuery query={.keys=q->keys,.fide=q->fide,.nkeys=(size_t)q->nkeys,
        .filters={.tiers=q->tiers,.ntiers=(size_t)q->ntiers,.entity_bits=q->bits,.nbits=(size_t)q->nbits,
                  .required=q->required,.hilbert=q->hilbert,.limit=q->limit,.offset=q->offset,.cap=q->capacity}};
    LpRosterRow *rows=calloc((size_t)q->limit,sizeof *rows);
    if(!rows){snprintf(error,capacity,"Cannot allocate roster selection");return -1;}
    int n=lp_read_players(pg,&query,rows,error,capacity);
    if(n>0){
        s->players=calloc((size_t)n,sizeof *s->players);
        if(!s->players){free(rows);snprintf(error,capacity,"Cannot allocate roster page");return -1;}
        s->n=n;
        Display d={0};
        Reader *r=reader_new(pg);reader_error_buffer(r,error,capacity);
        for(int i=0;i<n;i++){
            LpRosterRow *x=rows+i;
            LpEnginePlayer *o=s->players+i;
            *o=(LpEnginePlayer){.fide=x->fide,.games=x->games,.total=x->total,
                .registered=x->registered,.truncated=x->truncated};
            select_label(&d,&o->name,x->name);
            if(x->has_fide)select_label(&d,&o->digits,x->digits);
            if(x->has_title)select_label(&d,&o->title,x->title);
        }
        display(r,&d,error,capacity);
        reader_free(r);
    }
    free(rows);
    return n;
}

int32_t lp_engine_leaderboard(LpEngineHandle *h,const LpEngineLeaderQuery *query,const char *snapshot,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancel,void *context,
    LpEngineEdge **page,int32_t *count,char *error,size_t capacity){
    if(!page || !count || !error || capacity<2)return 2;
    *page=NULL;*count=0;*error=0;
    if(!query){snprintf(error,capacity,"Missing leader query");return 2;}
    Selection s={.query=query};
    int rc=lp_engine_read_page(h,authority,snapshot,cancel,context,leaders,&s,error,capacity);
    if(rc)lp_engine_edges_free(s.edges,s.n);
    else{*page=s.edges;*count=s.n;}
    return rc;
}

int32_t lp_engine_graph_walk(LpEngineHandle *h,const LpEngineWalkQuery *query,const char *snapshot,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancel,void *context,
    LpEngineEdge **page,int32_t *count,char *error,size_t capacity){
    if(!page || !count || !error || capacity<2)return 2;
    *page=NULL;*count=0;*error=0;
    if(!query){snprintf(error,capacity,"Missing walk query");return 2;}
    Selection s={.query=query};
    int rc=lp_engine_read_page(h,authority,snapshot,cancel,context,graph,&s,error,capacity);
    if(rc)lp_engine_edges_free(s.edges,s.n);
    else{*page=s.edges;*count=s.n;}
    return rc;
}

int32_t lp_engine_entity_web(LpEngineHandle *h,const LpEngineWebQuery *query,const char *snapshot,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancel,void *context,
    LpEngineEdge **page,int32_t *count,char *error,size_t capacity){
    if(!page || !count || !error || capacity<2)return 2;
    *page=NULL;*count=0;*error=0;
    if(!query){snprintf(error,capacity,"Missing web query");return 2;}
    Selection s={.query=query};
    int rc=lp_engine_read_page(h,authority,snapshot,cancel,context,web,&s,error,capacity);
    if(rc)lp_engine_edges_free(s.edges,s.n);
    else{*page=s.edges;*count=s.n;}
    return rc;
}

int lp_engine_players_snapshot(PGconn *pg,const LpEngineRosterQuery *q,LpEnginePlayer **out,int32_t *n,char *err,size_t cap){
    Selection s={.query=q};
    int rc=players(pg,&s,err,cap);
    *out=s.players;*n=s.n;
    return rc;
}

int32_t lp_engine_chess_players(LpEngineHandle *h,const LpEngineRosterQuery *query,const char *snapshot,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancel,void *context,
    LpEnginePlayer **page,int32_t *count,char *error,size_t capacity){
    if(!page || !count || !error || capacity<2)return 2;
    *page=NULL;*count=0;*error=0;
    if(!query){snprintf(error,capacity,"Missing roster query");return 2;}
    Selection s={.query=query};
    int rc=lp_engine_lane_page(LP_CHESS,h,authority,snapshot,cancel,context,players,&s,error,capacity);
    if(rc)lp_engine_chess_players_free(s.players,s.n);
    else{*page=s.players;*count=s.n;}
    return rc;
}

_Static_assert(sizeof(LpEngineSourceQuery)==20 && offsetof(LpEngineSourceQuery,limit)==16 &&
               sizeof(LpEngineHealth)==16 && offsetof(LpEngineHealth,registry_ready)==8,"roster ABI");

static int source_page(PGconn *pg,void *data,char *error,size_t capacity){
    Selection *s=data;
    const LpEngineSourceQuery *q=s->query;
    Args a={0};
    arg_id(&a,&q->source);
    arg_i32(&a,q->limit);
    PGresult *result=db_call_try(pg,LP_SQL_SOURCE_HANDLES,&a,error,capacity);
    args_free(&a);
    if(!result)return -1;
    int n=PQntuples(result);
    if(allocate_edges(s,n,error,capacity)){
        Display d={0};
        Reader *r=reader_new(pg);
        reader_error_buffer(r,error,capacity);
        for(int i=0;i<n;i++){
            LpEngineEdge *e=s->edges+i;
            e->parent=-1;
            e->matches=col_i64(result,i,4);
            select_label(&d,&e->claim,*col_id(result,i,0));
            select_label(&d,&e->source,*col_id(result,i,1));
            if(!PQgetisnull(result,i,2))select_label(&d,&e->relation,*col_id(result,i,2));
            select_label(&d,&e->target,*col_id(result,i,3));
        }
        display(r,&d,error,capacity);
        reader_free(r);
    }
    PQclear(result);
    return n;
}

int32_t lp_engine_source_roster(LpEngineHandle *h,const LpEngineSourceQuery *query,const char *snapshot,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancel,void *context,
    LpEngineEdge **page,int32_t *count,char *error,size_t capacity){
    if(!page || !count || !error || capacity<2)return 2;
    *page=NULL;*count=0;*error=0;
    if(!query || query->limit<0){snprintf(error,capacity,"Invalid source roster page");return 2;}
    Selection s={.query=query};
    int rc=lp_engine_read_page(h,authority,snapshot,cancel,context,source_page,&s,error,capacity);
    if(rc)lp_engine_edges_free(s.edges,s.n);
    else{*page=s.edges;*count=s.n;}
    return rc;
}

static int readiness(PGconn *pg,void *data,char *error,size_t capacity){
    PGresult *r=db_call_try(pg,LP_SQL_READINESS,NULL,error,capacity);
    if(!r || PQntuples(r)!=1){PQclear(r);return -1;}
    LpEngineHealth *out=data;
    out->registry_ready=col_bool(r,0,0);
    out->mask_present=col_bool(r,0,1);
    out->registrations=col_i64(r,0,2);
    PQclear(r);
    return 1;
}
int32_t lp_engine_health(LpEngineHandle *h,LpEngineCancelled cancel,void *context,
    LpEngineHealth *out,char *error,size_t capacity){
    if(!out || !error || capacity<2)return 2;
    *out=(LpEngineHealth){0};*error=0;
    return lp_engine_read_page(h,NULL,NULL,cancel,context,readiness,out,error,capacity);
}

_Static_assert(sizeof(LpEngineInventory)==24 && offsetof(LpEngineInventory,has_entities)==16,"inventory ABI");

void lp_engine_inventory_free(LpEngineInventory *p){
    if(!p)return;
    free(p->fingerprint);
    free(p->estate_json);
    *p=(LpEngineInventory){0};
}

static int inventory(PGconn *pg,void *data,char *error,size_t capacity){
    LpEngineInventory *p=data;
    PGresult *r=db_call_try(pg,LP_SQL_SUBSTRATE_INVENTORY,NULL,error,capacity);
    if(!r)return -1;
    bool valid=PQntuples(r)==1 && PQnfields(r)==4;
    for(int j=0;valid && j<4;j++)valid=!PQgetisnull(r,0,j);
    if(valid){
        p->fingerprint=strdup(PQgetvalue(r,0,0));
        p->has_entities=col_bool(r,0,1);
        p->has_standings=col_bool(r,0,2);
        p->estate_json=strdup(PQgetvalue(r,0,3));
        valid=p->fingerprint && p->estate_json;
    }
    PQclear(r);
    if(!valid)snprintf(error,capacity,"Incomplete substrate inventory");
    return valid?1:-1;
}

int32_t lp_engine_inventory(LpEngineHandle *h,LpEngineCancelled cancel,void *context,
    LpEngineInventory *out,char *error,size_t capacity){
    if(!out || !error || capacity<2)return 2;
    *out=(LpEngineInventory){0};*error=0;
    int rc=lp_engine_read_page(h,NULL,NULL,cancel,context,inventory,out,error,capacity);
    if(rc)lp_engine_inventory_free(out);
    return rc;
}
