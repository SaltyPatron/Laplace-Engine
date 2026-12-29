/* Preserve the two mask carriers and the exact winning match. A missing
 * physical path on a virtual leaf differs from a zero-valued path mask. */
#include "reader.h"
#include <stdio.h>

static bool valid_filters(const LpNameFilters *f)
{
    return (!f->ntiers || f->tiers) && (!f->nbits || f->entity_bits) &&
           (!f->hilbert || f->hilbert[0]<=f->hilbert[1]) &&
           f->limit>=0 && f->offset>=0 && f->cap>=0;
}

static void arg_name_filters(Args *a,const LpNameFilters *f)
{
    if (f->tiers) arg_i16_array(a,f->tiers,f->ntiers); else arg_null(a);
    if (f->entity_bits) arg_i32_array(a,f->entity_bits,f->nbits); else arg_null(a);
}

static void arg_page(Args *a,const LpNameFilters *f)
{
    arg_i32(a,f->limit); arg_i32(a,f->offset); arg_i32(a,f->cap);
}

static void arg_name_bounds(Args *a,const LpNameFilters *f)
{
    if (f->required) arg_raw(a,f->required,sizeof *f->required); else arg_null(a);
    for (int i=0;i<2;i++) {
        if (f->hilbert) arg_i64(a,f->hilbert[i]); else arg_null(a);
    }
}

static bool valid_page(const LpNameFilters *f,int n,int64_t total,bool truncated)
{
    return total>=(int64_t)f->offset+n && truncated==(f->cap>0 && total>f->cap);
}

int lp_read_names(PGconn *pg,const LpNameQuery *q,LpNameRow *out,int64_t *total,char *err,size_t errsz)
{
    if (total) *total=0;
    if (!pg || !q || !total || (q->nvariants && !q->variants) || (q->nmembers && !q->members) ||
        !valid_filters(&q->filters) || (!q->discover && !q->filters.cap) ||
        (q->filters.limit && (!q->filters.cap || q->filters.offset<q->filters.cap) && !out)) {
        if (err && errsz) snprintf(err,errsz,"Invalid name query filters or output buffer");
        return -1;
    }
    const LpNameFilters *f=&q->filters;
    Args a={0};
    arg_name_filters(&a,f);
    if (q->root) arg_id(&a,q->root); else arg_null(&a);
    arg_page(&a,f);
    if (q->variants) arg_ids(&a,q->variants,q->nvariants); else arg_null(&a);
    if (q->members) arg_ids(&a,q->members,q->nmembers); else arg_null(&a);
    arg_bool(&a,q->discover);
    arg_name_bounds(&a,f);
    PGresult *r=db_call_try(pg,LP_SQL_NAME_HANDLES,&a,err,errsz);
    args_free(&a);
    if (!r) return -1;
    int n=PQntuples(r);
    if (PQnfields(r)!=13) goto invalid;
    if (n==1 && PQgetisnull(r,0,0)) {
        for (int j=1;j<11;j++) if (!PQgetisnull(r,0,j)) goto invalid;
        if (PQfformat(r,11)!=1 || PQfformat(r,12)!=1 ||
            PQgetlength(r,0,11)!=8 || PQgetlength(r,0,12)!=1) goto invalid;
        int64_t entries=col_i64(r,0,11);
        if (entries<1 || col_bool(r,0,12)!=(f->cap>0 && entries>f->cap) ||
            (f->limit && f->offset<entries && (!f->cap || f->offset<f->cap))) goto invalid;
        *total=entries;
        PQclear(r);
        return 0;
    }
    if (n>f->limit || (n && f->cap && n>f->cap-f->offset)) goto invalid;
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
            !valid_page(f,n,row.total,row.truncated) ||
            (i && row.total!=out[0].total)) goto invalid;
        if (em) row.entity_mask=(uint64_t)col_i64(r,i,3);
        if (path) row.path_mask=col_mask256(r,i,4);
        if (standing) { row.rating=col_rating(r,i,6);row.confidence=col_f64(r,i,9); }
        out[i]=row;
    }
    if (n) *total=out[0].total;
    PQclear(r);
    return n;
invalid:
    PQclear(r);
    if (err && errsz) snprintf(err,errsz,"Invalid binary name page");
    return -1;
}

int lp_read_players(PGconn *pg,const LpRosterQuery *q,LpRosterRow *out,char *err,size_t errsz)
{
    if (!pg || !q || (q->nkeys && !q->keys) || !valid_filters(&q->filters) ||
        !q->filters.cap || !q->filters.limit || !out) {
        if (err && errsz) snprintf(err,errsz,"Invalid roster filters or output buffer");
        return -1;
    }
    const LpNameFilters *f=&q->filters;
    Args a={0};
    arg_name_filters(&a,f);
    if (q->keys) arg_ids(&a,q->keys,q->nkeys); else arg_null(&a);
    arg_page(&a,f);
    if (q->fide) arg_id(&a,q->fide); else arg_null(&a);
    arg_name_bounds(&a,f);
    PGresult *r=db_call_try(pg,LP_SQL_CHESS_PLAYER_HANDLES,&a,err,errsz);
    args_free(&a);
    if (!r) return -1;
    int n=PQntuples(r);
    if (PQnfields(r)!=8 || n>f->limit || (n && n>f->cap-f->offset)) goto invalid;
    static const int widths[]={sizeof(lp_id),8,1,sizeof(lp_id),sizeof(lp_id),sizeof(lp_id),8,1};
    for (int i=0;i<n;i++) {
        bool fide=!PQgetisnull(r,i,3), title=!PQgetisnull(r,i,5);
        if (fide==PQgetisnull(r,i,4) || (title && !fide)) goto invalid;
        for (int j=0;j<8;j++) {
            if (j>=3 && j<=5 && PQgetisnull(r,i,j)) continue;
            if (PQfformat(r,j)!=1 || PQgetlength(r,i,j)!=widths[j]) goto invalid;
        }
        LpRosterRow row={.name=*col_id(r,i,0),.games=col_i64(r,i,1),.registered=col_bool(r,i,2),
            .has_fide=fide,.has_title=title,.total=col_i64(r,i,6),.truncated=col_bool(r,i,7)};
        if (row.games<0 || (fide && !row.registered) || !valid_page(f,n,row.total,row.truncated) ||
            (i && (row.total!=out[0].total || row.games>out[i-1].games))) goto invalid;
        if (fide) { row.fide=*col_id(r,i,3); row.digits=*col_id(r,i,4); }
        if (title) row.title=*col_id(r,i,5);
        out[i]=row;
    }
    PQclear(r);
    return n;
invalid:
    PQclear(r);
    if (err && errsz) snprintf(err,errsz,"Invalid binary player page");
    return -1;
}
