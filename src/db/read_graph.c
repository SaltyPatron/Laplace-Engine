/* The web is a settled predecessor tree. Keep the original claim orientation
 * in the cached trajectory even when an edge was traversed in reverse. */
#include "reader.h"
#include <math.h>
#include <stdio.h>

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
        for (int k=0;k<17;k++)
            if (PQgetisnull(q,i,k) || (widths[k] && PQgetlength(q,i,k)!=widths[k])) goto invalid;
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
