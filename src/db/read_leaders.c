/* Identity and numeric standing only. Preserve missing structure and
 * relationless claims independently of the bits of any handle. */
#include "reader.h"
#include <stdio.h>

int lp_read_leaders(PGconn *pg,const lp_id *predicates,size_t count,
                    const lp_mask256 *required,int16_t tier,int64_t minimum,
                    int limit,int offset,bool by_matches,LpLeaderRow *out,
                    char *err,size_t errsz)
{
    if ((count && !predicates) || (limit && !out) || tier < -1 || tier > 255 ||
        minimum < 1 || limit < 0 || offset < 0) {
        if (err && errsz) snprintf(err,errsz,"Invalid leaderboard filters or output buffer");
        return -1;
    }
    Args args={0};
    if (predicates) arg_ids(&args,predicates,count); else arg_null(&args);
    if (required) arg_raw(&args,required,sizeof *required); else arg_null(&args);
    if (tier>=0) arg_i16(&args,tier); else arg_null(&args);
    arg_i64(&args,minimum);
    arg_i32(&args,limit);
    arg_i32(&args,offset);
    arg_bool(&args,by_matches);
    PGresult *q=db_call_try(pg,LP_SQL_LEADER_HANDLES,&args,err,errsz);
    args_free(&args);
    if (!q) return -1;
    int n=PQntuples(q);
    if (n>limit || PQnfields(q)!=11) goto invalid;
    for (int i=0;i<n;i++) {
        bool relation=!PQgetisnull(q,i,1), parts=!PQgetisnull(q,i,2), path=!PQgetisnull(q,i,10);
        if ((relation && !parts) || parts!=(!PQgetisnull(q,i,3)) || (parts && !path)) goto invalid;
        for (int j=0;j<4;j++) {
            if (j && PQgetisnull(q,i,j)) continue;
            if (PQgetlength(q,i,j)!=sizeof(lp_id)) goto invalid;
        }
        for (int j=4;j<9;j++) if (PQgetlength(q,i,j)!=8) goto invalid;
        if (PQgetlength(q,i,9)!=2) goto invalid;
        LpLeaderRow row={.claim=*col_id(q,i,0),.rating=col_rating(q,i,4),
            .matches=col_i64(q,i,7),.confidence=col_f64(q,i,8),.tier=col_i16(q,i,9),
            .has_predicate=relation,.has_parts=parts,.has_path=path};
        if (relation) row.predicate=*col_id(q,i,1);
        if (parts) { row.subject=*col_id(q,i,2); row.object=*col_id(q,i,3); }
        if (path) row.mask=col_mask256(q,i,10);
        out[i]=row;
    }
    PQclear(q);
    return n;
invalid:
    PQclear(q);
    if (err && errsz) snprintf(err,errsz,"Unexpected binary leaderboard result");
    return -1;
}
