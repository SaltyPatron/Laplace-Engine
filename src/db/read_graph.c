/* The web is a settled predecessor tree. Keep the original claim orientation
 * in the cached trajectory even when an edge was traversed in reverse. */
#include "reader.h"
#include <math.h>
#include <stdio.h>

static bool graph_columns(PGresult *q,int row,const int *widths,int optional)
{
    for (int k=0;k<PQnfields(q);k++) {
        if (PQgetisnull(q,row,k)) {
            if (k!=optional) return false;
        } else if (widths[k] && PQgetlength(q,row,k)!=widths[k]) return false;
    }
    return true;
}

static bool supports_edge(const LpWebQuery *query,const LpWebRow *edge,lp_path path)
{
    lp_claim_parts p;
    if (!lp_claim_decode(path,&p)) return false;
    if (p.arity>3) {
        if (!lp_id_eq(&edge->target,&edge->claim) ||
            !lp_id_eq(&edge->relation,&query->trajectory)) return false;
        for (size_t i=0;i<path.n;i++) {
            lp_id id=lp_path_id(path,i);
            if (lp_id_eq(&id,&edge->source)) return true;
        }
        return false;
    }
    return lp_id_eq(&edge->relation,p.has_relation ? &p.rel : &query->member) &&
           ((lp_id_eq(&edge->source,&p.subj) && lp_id_eq(&edge->target,&p.obj)) ||
            (lp_id_eq(&edge->source,&p.obj) && lp_id_eq(&edge->target,&p.subj)));
}

int lp_read_web(PGconn *pg,Reader *reader,const LpWebQuery *query,LpWebRow *out,
                char *err,size_t errsz)
{
    if (!query || query->hops<0 || query->hops>INT16_MAX || query->fanout<0 ||
        query->max_nodes<0 || (query->max_nodes>1 && !out) ||
        !isfinite(query->hop_tax) || query->hop_tax<0) {
        if (err && errsz) snprintf(err,errsz,"Invalid web filters or output buffer");
        return -1;
    }
    Args args={0};
    arg_id(&args,&query->seed);
    arg_i32(&args,query->hops);
    arg_i32(&args,query->fanout);
    arg_i32(&args,query->max_nodes);
    arg_id(&args,&query->member);
    arg_id(&args,&query->trajectory);
    arg_f64_bin(&args,query->hop_tax);
    PGresult *q=db_call_try(pg,LP_SQL_ENTITY_WEB_HANDLES,&args,err,errsz);
    args_free(&args);
    if (!q) return -1;
    int n=PQntuples(q);
    if (PQnfields(q)!=17 || (n && n>=query->max_nodes)) goto invalid;
    for (int i=0;i<n;i++) {
        static const int widths[]={sizeof(lp_id),sizeof(lp_id),sizeof(lp_id),2,8,8,8,1,
                                  sizeof(lp_id),8,8,8,8,0,sizeof(lp_mask256),8,1};
        if (!graph_columns(q,i,widths,-1)) goto invalid;
        LpWebRow row={.source=*col_id(q,i,0),.relation=*col_id(q,i,1),.target=*col_id(q,i,2),
            .hop=col_i16(q,i,3),.confidence=col_f64(q,i,4),.witnesses=col_i64(q,i,5),
            .complete_weight=col_f64(q,i,6),.refuted=col_bool(q,i,7),.claim=*col_id(q,i,8),
            .rating=col_rating(q,i,9),.matches=col_i64(q,i,12),.mask=col_mask256(q,i,14),
            .cost=col_f64(q,i,15),.truncated=col_bool(q,i,16)};
        if (row.hop<1 || row.hop>query->hops || row.witnesses<0 || row.matches<0 ||
            !isfinite(row.cost) || !isfinite(row.confidence) || !isfinite(row.complete_weight) ||
            !isfinite(row.rating.rating) || !isfinite(row.rating.deviation) ||
            !isfinite(row.rating.volatility) || (i && row.truncated!=out[0].truncated) ||
            !supports_edge(query,&row,col_path(q,i,13))) goto invalid;
        out[i]=row;
    }
    if (reader) for (int i=0;i<n;i++)
        reader_store_path(reader,&out[i].claim,col_path(q,i,13),out[i].mask);
    PQclear(q);
    return n;
invalid:
    PQclear(q);
    if (err && errsz) snprintf(err,errsz,"Invalid binary entity web or inconsistent claim path");
    return -1;
}

static bool walk_edge(const LpWalkRow *r,lp_path path)
{
    lp_claim_parts p;
    if (!lp_claim_decode(path,&p) || p.has_relation!=r->has_relation ||
        (p.has_relation && !lp_id_eq(&p.rel,&r->relation))) return false;
    return lp_id_eq(&r->predecessor,r->forward ? &p.subj : &p.obj) &&
           lp_id_eq(&r->target,r->forward ? &p.obj : &p.subj);
}

int lp_read_walk(PGconn *pg,Reader *reader,const LpWalkQuery *query,LpWalkRow **out,
                 char *err,size_t errsz)
{
    if (out) *out=NULL;
    if (!query || !out || (query->nrelations && !query->relations) || query->depth<1 ||
        query->breadth<1 || query->limit<1 || !isfinite(query->hop_tax) || query->hop_tax<0) {
        if (err && errsz) snprintf(err,errsz,"Invalid trace relation filter or budget");
        return -1;
    }
    Args args={0};
    arg_id(&args,&query->seed);
    if (query->relations) arg_ids(&args,query->relations,query->nrelations);
    else arg_null(&args);
    arg_i32(&args,query->depth);
    arg_i32(&args,query->breadth);
    arg_i32(&args,query->limit);
    arg_bool(&args,query->directed);
    arg_f64_bin(&args,query->hop_tax);
    PGresult *q=db_call_try(pg,LP_SQL_WALK_TRACE_HANDLES,&args,err,errsz);
    args_free(&args);
    if (!q) return -1;
    int n=PQntuples(q);
    LpWalkRow *rows=n ? lp_alloc((size_t)n*sizeof *rows) : NULL;
    lp_idmap *seen=lp_idmap_new();
    static const int widths[]={4,sizeof(lp_id),sizeof(lp_id),sizeof(lp_id),sizeof(lp_id),
                              1,8,8,8,8,8,8,8,0,sizeof(lp_mask256),1};
    if (PQnfields(q)!=16) goto invalid;
    for (int i=0;i<n;i++) {
        if (!graph_columns(q,i,widths,4)) goto invalid;
        LpWalkRow r={.hops=col_i32(q,i,0),.target=*col_id(q,i,1),.predecessor=*col_id(q,i,2),
            .claim=*col_id(q,i,3),.has_relation=!PQgetisnull(q,i,4),.forward=col_bool(q,i,5),
            .confidence=col_f64(q,i,6),.cost=col_f64(q,i,7),.witnesses=col_i64(q,i,8),
            .rating=col_rating(q,i,9),.matches=col_i64(q,i,12),.mask=col_mask256(q,i,14),
            .truncated=col_bool(q,i,15),.parent=-1};
        if (r.has_relation) r.relation=*col_id(q,i,4);
        if (r.hops<1 || r.hops>query->depth || (query->directed && !r.forward) ||
            lp_id_eq(&r.target,&query->seed) || !isfinite(r.cost) || !isfinite(r.confidence) ||
            !isfinite(r.rating.rating) || !isfinite(r.rating.deviation) ||
            !isfinite(r.rating.volatility) || r.witnesses<0 || r.matches<0 ||
            !walk_edge(&r,col_path(q,i,13))) goto invalid;
        if (r.hops==1) {
            if (!lp_id_eq(&r.predecessor,&query->seed)) goto invalid;
        } else {
            r.parent=(int)lp_idmap_find(seen,&r.predecessor);
            if (r.parent<0 || rows[r.parent].hops!=r.hops-1 || rows[r.parent].cost>r.cost) goto invalid;
        }
        if (i) {
            const LpWalkRow *p=rows+i-1;
            if (p->truncated!=r.truncated || p->hops>r.hops || (p->hops==r.hops &&
                (p->cost>r.cost || (p->cost==r.cost && lp_id_cmp(&p->target,&r.target)>=0)))) goto invalid;
            if (i>=query->limit && (p->hops!=r.hops || p->cost!=r.cost)) goto invalid;
        }
        if (lp_idmap_put(seen,&r.target,NULL)!=(size_t)i) goto invalid;
        rows[i]=r;
    }
    if (reader) for (int i=0;i<n;i++)
        reader_store_path(reader,&rows[i].claim,col_path(q,i,13),rows[i].mask);
    lp_idmap_free(seen);
    PQclear(q);
    *out=rows;
    return n;
invalid:
    lp_idmap_free(seen);
    lp_free(rows);
    PQclear(q);
    if (err && errsz) snprintf(err,errsz,"Invalid walk predecessor, ranking or binary proof");
    return -1;
}
