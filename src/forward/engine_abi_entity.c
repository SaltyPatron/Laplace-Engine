/* The facets, ordered physical vertices, scoped peers and witnessed web
 * belong to one MVCC view. No nested lane or snapshot acquisition. */
#include "engine_abi_reads.h"
#include "core/engine.h"
#include "db/reader.h"
#include <stdio.h>
#include <stdlib.h>

_Static_assert(sizeof(LpEnginePeerQuery)==28 && sizeof(LpEnginePeer)==80 &&
    offsetof(LpEnginePeer,paths)==40 && sizeof(LpEngineVertex)==40,"peer ABI");
_Static_assert(sizeof(LpEngineEntityQuery)==88 && sizeof(LpEngineEntity)==192 &&
    offsetof(LpEngineEntity,vertices)==152 && offsetof(LpEngineEntity,tier)==188,"entity ABI");

typedef struct {
    const LpEnginePeerQuery *q;
    LpEnginePeer *rows;
    int n;
} Peers;

void lp_engine_peers_free(LpEnginePeer *rows,int32_t n){
    for(int i=0;rows && i<n;i++)free(rows[i].peer.text);
    free(rows);
}

static int peer_page(PGconn *pg,void *ctx,char *err,size_t cap){
    Peers *p=ctx;
    const LpEnginePeerQuery *q=p->q;
    Args a={0};
    arg_id(&a,&q->seed);arg_i32(&a,q->limit);
    if(q->path_budget)arg_i32(&a,q->path_budget);else arg_null(&a);
    PGresult *rows=db_call_try(pg,LP_SQL_COOCCURRENCE_HANDLES,&a,err,cap);
    args_free(&a);
    if(!rows)return -1;
    p->n=PQntuples(rows);
    if(p->n<1 || p->n>q->limit || !(p->rows=calloc((size_t)p->n,sizeof *p->rows))){
        snprintf(err,cap,"Missing or unaddressable peer page");
        PQclear(rows);return -1;
    }
    Ids ids={0};
    for(int i=0;i<p->n;i++){
        LpEnginePeer *row=p->rows+i;
        row->examined=col_i64(rows,i,3);row->total=col_i64(rows,i,4);
        row->clipped=col_i64(rows,i,5);row->truncated=col_bool(rows,i,6);
        if(PQgetisnull(rows,i,0)){
            if(p->n!=1)snprintf(err,cap,"Metadata in a nonempty peer page");
            continue;
        }
        row->peer.id=*col_id(rows,i,0);row->paths=col_i64(rows,i,1);
        row->salience=col_f64(rows,i,2);
        lp_push(&ids,row->peer.id);
    }
    PQclear(rows);
    if(ids.n && !*err){
        Reader *r=reader_new(pg);reader_error_buffer(r,err,cap);
        reader_prefetch(r,ids.v,ids.n,q->preview_bytes);
        for(size_t i=0;i<ids.n && !*err;i++){
            LpEngineLabel *field=&p->rows[i].peer;
            field->text=reader_preview(r,&field->id,q->preview_bytes,&field->bytes);
        }
        reader_free(r);
    }
    lp_vec_free(&ids);
    return p->n;
}

int32_t lp_engine_cooccurrence(LpEngineHandle *h,const LpEnginePeerQuery *q,const char *snapshot,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancel,void *ctx,
    LpEnginePeer **out,int32_t *count,char *err,size_t cap){
    if(!out || !count || !err || cap<2)return 2;
    *out=NULL;*count=0;*err=0;
    if(!q || q->limit<1 || q->path_budget<0 || q->preview_bytes<=0){
        snprintf(err,cap,"Invalid cooccurrence page bounds");return 2;
    }
    Peers p={.q=q};
    int rc=lp_engine_read_page(h,authority,snapshot,cancel,ctx,peer_page,&p,err,cap);
    if(rc)lp_engine_peers_free(p.rows,p.n);
    else{*out=p.rows;*count=p.n;}
    return rc;
}

void lp_engine_entities_free(LpEngineEntity *rows,int32_t n){
    for(int i=0;rows && i<n;i++){
        LpEngineEntity *e=rows+i;
        free(e->entity.text);
        for(int j=0;e->vertices && j<e->nvertices;j++)free(e->vertices[j].child.text);
        free(e->vertices);
        lp_engine_peers_free(e->peers,e->npeers);
        lp_engine_edges_free(e->edges,e->nedges);
    }
    free(rows);
}

typedef struct {
    const LpEngineEntityQuery *q;
    LpEngineEntity *entry;
} EntityPage;

static int entity_page(PGconn *pg,void *ctx,char *err,size_t cap){
    EntityPage *page=ctx;
    const LpEngineEntityQuery *q=page->q;
    const lp_id *id=&q->web.seed;
    Args a={0};
    arg_ids(&a,id,1);
    PGresult *row=db_call_try(pg,LP_SQL_EXPLORE_FACETS,&a,err,cap);
    args_free(&a);
    if(!row)return -1;
    if(!PQntuples(row)){PQclear(row);return 0;}
    LpEngineEntity *e=page->entry=calloc(1,sizeof *e);
    if(!e || PQntuples(row)!=1){
        snprintf(err,cap,"Invalid entity facet page");PQclear(row);return -1;
    }
    e->entity.id=*id;e->tier=col_i16(row,0,0);e->mask=col_i64(row,0,1);e->hilbert=col_i64(row,0,2);
    e->x=col_f64(row,0,3);e->y=col_f64(row,0,4);e->z=col_f64(row,0,5);e->m=col_f64(row,0,6);
    if(!PQgetisnull(row,0,7)){
        e->has_standing=1;e->rating=col_f64(row,0,7);e->deviation=col_f64(row,0,8);
        e->volatility=col_f64(row,0,9);e->matches=col_i64(row,0,10);
    }
    PQclear(row);
    Reader *r=reader_new(pg);reader_error_buffer(r,err,cap);
    size_t n=0;
    const lp_realize_child *v=reader_children(r,id,&n,&e->path_mask);
    e->vertex_total=(int64_t)n;
    e->nvertices=n>(size_t)q->vertices?q->vertices:(int)n;
    if(e->nvertices && !(e->vertices=calloc((size_t)e->nvertices,sizeof *e->vertices))){
        snprintf(err,cap,"Cannot allocate physical page");reader_free(r);return -1;
    }
    /* Copy the borrowed span before prefetch can extend the reader arena. */
    Ids ids={0};lp_push(&ids,*id);
    for(int i=0;i<e->nvertices;i++){
        LpEngineVertex *vertex=e->vertices+i;
        vertex->child.id=v[i].id;vertex->run=v[i].run;vertex->said=v[i].said;
        lp_push(&ids,v[i].id);
    }
    reader_prefetch(r,ids.v,ids.n,q->preview_bytes);
    for(size_t i=0;i<ids.n && !*err;i++){
        LpEngineLabel *label=i?&e->vertices[i-1].child:&e->entity;
        label->text=reader_preview(r,&label->id,q->preview_bytes,&label->bytes);
    }
    lp_vec_free(&ids);reader_free(r);
    if(*err)return -1;
    if(q->peers){
        LpEnginePeerQuery pq={*id,q->peers,q->path_budget,q->preview_bytes};
        Peers p={.q=&pq};
        int rc=peer_page(pg,&p,err,cap);
        e->peers=p.rows;e->npeers=p.n;
        if(rc<0 || *err)return -1;
    }
    if(q->web.max_nodes>1 && lp_engine_web_snapshot(pg,&q->web,&e->edges,&e->nedges,err,cap)<0)return -1;
    return 1;
}

int32_t lp_engine_explore_entity(LpEngineHandle *h,const LpEngineEntityQuery *q,const char *snapshot,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancel,void *ctx,
    LpEngineEntity **out,int32_t *count,char *err,size_t cap){
    if(!out || !count || !err || cap<2)return 2;
    *out=NULL;*count=0;*err=0;
    if(!q || q->vertices<0 || q->peers<0 || q->path_budget<0 || (!q->peers && q->path_budget) ||
       q->preview_bytes<=0 || q->web.max_nodes<1 || q->web.hops<0 || q->web.fanout<0){
        snprintf(err,cap,"Invalid entity page bounds");return 2;
    }
    EntityPage p={.q=q};
    int rc=lp_engine_read_page(h,authority,snapshot,cancel,ctx,entity_page,&p,err,cap);
    if(rc)lp_engine_entities_free(p.entry,1);
    else{*out=p.entry;*count=p.entry?1:0;}
    return rc;
}
