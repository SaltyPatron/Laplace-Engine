/* Preserve the two mask carriers and the exact winning match. A missing
 * physical path on a virtual leaf differs from a zero-valued path mask. */
#include "reader.h"
#include <stdio.h>

int lp_read_names(PGconn *pg,const LpNameQuery *q,LpNameRow *out,char *err,size_t errsz)
{
    if (!pg || !q || (q->nvariants && !q->variants) || (q->nmembers && !q->members) ||
        (q->ntiers && !q->tiers) || (q->nbits && !q->entity_bits) ||
        (q->hilbert && q->hilbert[0]>q->hilbert[1]) ||
        q->limit<0 || q->offset<0 || q->cap<1 || (q->limit && !out)) {
        if (err && errsz) snprintf(err,errsz,"Invalid name query filters or output buffer");
        return -1;
    }
    Args a={0};
    if (q->tiers) arg_i16_array(&a,q->tiers,q->ntiers); else arg_null(&a);
    if (q->entity_bits) arg_i32_array(&a,q->entity_bits,q->nbits); else arg_null(&a);
    if (q->root) arg_id(&a,q->root); else arg_null(&a);
    arg_i32(&a,q->limit); arg_i32(&a,q->offset); arg_i32(&a,q->cap);
    if (q->variants) arg_ids(&a,q->variants,q->nvariants); else arg_null(&a);
    if (q->members) arg_ids(&a,q->members,q->nmembers); else arg_null(&a);
    arg_bool(&a,q->discover);
    if (q->required) arg_raw(&a,q->required,sizeof *q->required); else arg_null(&a);
    for (int i=0;i<2;i++) {
        if (q->hilbert) arg_i64(&a,q->hilbert[i]); else arg_null(&a);
    }
    PGresult *r=db_call_try(pg,LP_SQL_NAME_HANDLES,&a,err,errsz);
    args_free(&a);
    if (!r) return -1;
    int n=PQntuples(r);
    if (PQnfields(r)!=13 || n>q->limit || (n && n>q->cap-q->offset)) goto invalid;
    static const int widths[]={sizeof(lp_id),sizeof(lp_id),2,8,sizeof(lp_mask256),2,8,8,8,8,8,8,1};
    for (int i=0;i<n;i++) {
        bool em=!PQgetisnull(r,i,3), path=!PQgetisnull(r,i,4), standing=!PQgetisnull(r,i,6);
        for (int j=0;j<13;j++) {
            if ((j==3 && !em) || (j==4 && !path)) continue;
            if (j>=6 && j<=9 && !standing) {
                if (!PQgetisnull(r,i,j)) goto invalid;
                continue;
            }
            if (PQfformat(r,j)!=1 || PQgetlength(r,i,j)!=widths[j]) goto invalid;
        }
        LpNameRow row={.id=*col_id(r,i,0),.matched=*col_id(r,i,1),.tier=col_i16(r,i,2),
            .kind=col_i16(r,i,5),.matches=col_i64(r,i,10),.total=col_i64(r,i,11),
            .truncated=col_bool(r,i,12),.has_entity_mask=em,.has_path=path,.has_standing=standing};
        if (row.tier<0 || (row.tier>0 && (!em || !path)) ||
            row.total<(int64_t)q->offset+n || row.truncated!=(row.total>q->cap) ||
            (i && row.total!=out[0].total)) goto invalid;
        if (em) row.entity_mask=(uint64_t)col_i64(r,i,3);
        if (path) row.path_mask=col_mask256(r,i,4);
        if (standing) { row.rating=col_rating(r,i,6);row.confidence=col_f64(r,i,9); }
        out[i]=row;
    }
    PQclear(r);
    return n;
invalid:
    PQclear(r);
    if (err && errsz) snprintf(err,errsz,"Invalid binary name page");
    return -1;
}
