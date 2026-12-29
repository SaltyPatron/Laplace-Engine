/* Keep each nominated subject coupled to its selected outgoing claim. */
#include "reader.h"
#include <stdio.h>
#include <string.h>

int lp_read_claim_subjects(PGconn *pg, const lp_id *members, size_t n,
                           const lp_id *relations, size_t nr, const lp_id *excluded, size_t nx,
                           int limit, int offset, LpSubjectProof *out, char *err, size_t errsz)
{
    if (!pg || (n && !members) || (nr && !relations) || (nx && !excluded) ||
        limit < 0 || offset < 0 || (limit && !out)) {
        if (err && errsz) snprintf(err,errsz,"Invalid claim subject filters or output buffer");
        return -1;
    }
    if (!limit || !n || !nr) return 0;
    Args a = {0};
    arg_ids(&a,members,n);
    arg_ids(&a,relations,nr);
    if (nx) arg_ids(&a,excluded,nx); else arg_null(&a);
    arg_i32(&a,limit);
    arg_i32(&a,offset);
    PGresult *r = db_call_try(pg,LP_SQL_CLAIM_SUBJECTS,&a,err,errsz);
    args_free(&a);
    if (!r) return -1;
    int count = PQntuples(r);
    if (count > limit || PQnfields(r) != 7) goto invalid;
    static const int widths[] = {sizeof(lp_id),2,sizeof(lp_id),sizeof(lp_id),sizeof(lp_id),8,8};
    for (int i=0; i<count; ++i) {
        for (int j=0; j<7; ++j)
            if (PQfformat(r,j)!=1 || PQgetlength(r,i,j)!=widths[j]) goto invalid;
        LpSubjectProof row = {.subject=*col_id(r,i,0),.tier=col_i16(r,i,1),.claim=*col_id(r,i,2),
            .relation=*col_id(r,i,3),.object=*col_id(r,i,4),.confidence=col_f64(r,i,5),.matches=col_i64(r,i,6)};
        if (row.tier < 0 || (i && (row.tier < out[i-1].tier ||
            (row.tier == out[i-1].tier && memcmp(row.subject.b,out[i-1].subject.b,sizeof(lp_id))<=0)))) goto invalid;
        out[i]=row;
    }
    PQclear(r);
    return count;
invalid:
    PQclear(r);
    if (err && errsz) snprintf(err,errsz,"Invalid binary claim subject page");
    return -1;
}
