/* Connection-owned containment projections over the shared Native indexed reader. */
#include "engine.h"
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void id_text(const lp_id *id, char out[33]){ lp_id_hex(id, out); }

/* A trajectory's constituents in order, runs written out, from a path as the database sends it. What a record says, its
 * claims and the voices that say them (LP_SAID_CLAIM, LP_SAID_VOICE), is no part of its content's order: they are left
 * out, and a record reads as its thing. */
Run run_of(const uint8_t *ewkb, size_t len){
    lp_path p = lp_path_of(ewkb, len); size_t n = lp_path_len(p); Run r = { malloc(sizeof(lp_id) * (n ? n : 1)), 0 };
    for (size_t i = 0; i < p.n; i++) { double m; memcpy(&m, p.v + i * 32 + 24, 8); uint32_t sd = lp_m_said(m); if (sd == LP_SAID_CLAIM || sd == LP_SAID_VOICE) continue;
        lp_id id = lp_path_id(p, i); uint32_t run = lp_path_run(p, i); for (uint32_t k = 0; k < run; k++) r.id[r.n++] = id; }
    return r;
}


/* Duplicate holders share one standing lookup; request occurrences keep their
 * own path buffers and source positions. No partition names cross this API. */
static void standings_of(PGconn *pg,Hold *holds,int count){
    lp_idmap *wanted=lp_idmap_sized(sizeof(int));
    int *links=malloc(sizeof(int)*(size_t)(count?count:1));
    for(int i=count-1;i>=0;i--){
        bool fresh;size_t at=lp_idmap_put(wanted,&holds[i].entity,&fresh);
        int *head=lp_idmap_at(wanted,at);if(fresh)*head=-1;links[i]=*head;*head=i;
    }
    Args args={0};size_t n=lp_idmap_count(wanted);
    for(size_t begin=0;begin<n;){
        size_t amount=n-begin;if(amount>DB_ID_WINDOW)amount=DB_ID_WINDOW;
        args_reset(&args);arg_ids(&args,lp_idmap_keys(wanted)+begin,amount);
        PGresult *rows=db_call(pg,LP_SQL_STANDINGS,&args);
        for(int row=0;row<PQntuples(rows);row++){
            size_t at=begin+(size_t)col_i64(rows,row,0)-1;
            for(int i=*(int *)lp_idmap_at(wanted,at);i>=0;i=links[i]){
                holds[i].r=col_rating(rows,row,1);holds[i].matches=col_i64(rows,row,4);holds[i].stood=1;
            }
        }
        PQclear(rows);begin+=amount;
    }
    args_free(&args);free(links);lp_idmap_free(wanted);
}
static Hold *unpack_holders(PGconn *pg,PGresult *rows,int nkeys,int each,int standing,int *hub,int *nout,PGresult **owner);
Hold *joint_holders(PGconn *pg,const lp_id *keys,int nkeys,int kinds,
                    const lp_id *witnesses,int nwitnesses,int scoped,int *nout,PGresult **owner){
    *owner=NULL;
    *nout=0;
    if(nkeys<2 || (scoped && nwitnesses<=0))return NULL;
    Args args={0};
    arg_ids(&args,keys,(size_t)nkeys);
    arg_i16(&args,(int16_t)kinds);
    if(scoped)arg_ids(&args,witnesses,(size_t)nwitnesses);
    else arg_null(&args);
    PGresult *rows=db_call(pg,LP_SQL_JOINT_HOLDERS,&args);
    args_free(&args);
    return unpack_holders(pg,rows,nkeys,2,1,NULL,nout,owner);
}
static Hold *holders_scoped(PGconn *pg,const lp_id *keys,int nkeys,int floor,int each,int standing,
                            const lp_id *required,int cap,int kinds,int endpoint,
                            const lp_id *witnesses,int nwitnesses,int scoped,int *hub,int *nout){
    *nout=0;if(!nkeys)return NULL;
    if(scoped && (!witnesses || nwitnesses<=0)){
        if(hub)memset(hub,0,sizeof(int)*2*(size_t)nkeys);
        return NULL;
    }
    Args args={0};arg_ids(&args,keys,(size_t)nkeys);
    arg_ids(&args,required,required?1:0);
    PGresult *rows;
    if(!each){
        arg_i16(&args,(int16_t)floor);arg_i16(&args,(int16_t)kinds);
        rows=db_call(pg,LP_SQL_CONTAINERS_ABOVE,&args);
    }else{
        arg_bool(&args,each==1);arg_i16(&args,(int16_t)floor);arg_i64(&args,(int64_t)cap);
        arg_i16(&args,(int16_t)kinds);arg_null(&args);arg_i16(&args,(int16_t)endpoint);
        if(scoped){
            arg_ids(&args,witnesses,(size_t)nwitnesses);
            rows=db_call(pg,LP_SQL_HOLDERS_WITH_STANDINGS_SCOPED,&args);
        }else{
            rows=db_call(pg,standing?LP_SQL_HOLDERS_WITH_STANDINGS:LP_SQL_HOLDERS,&args);
        }
    }
    args_free(&args);
    return unpack_holders(pg,rows,nkeys,each,standing,hub,nout,NULL);
}
static Hold *unpack_holders(PGconn *pg,PGresult *rows,int nkeys,int each,int standing,int *hub,int *nout,PGresult **owner){
    lp_vec(Hold) out={0};
    for(int row=0;row<PQntuples(rows);row++){
        int64_t source=each?col_i64(rows,row,0):0;
        if(each==1 && (source<1 || source>nkeys)){
            fprintf(stderr,"holder ordinal outside requested key batch\n");
            PQclear(rows);exit(1);
        }
        int ordinal=(int)source;
        int col_base=each?1:0;
        int claim=(int)col_i16(rows,row,col_base+4);
        if(each && col_bool(rows,row,6)){
            if(hub && ordinal>0 && ordinal<=nkeys)hub[2*(ordinal-1)+(claim?0:1)]=1;
            continue;
        }
        Hold hold={.src=each==1?ordinal-1:each==2?-1:0,.entity=*col_id(rows,row,col_base),
            .tier=col_i16(rows,row,col_base+2),.claim=(uint8_t)claim,.path_len=PQgetlength(rows,row,col_base+1)};
        if(!PQgetisnull(rows,row,col_base+3) && PQgetlength(rows,row,col_base+3)==sizeof(lp_mask256)){
            memcpy(&hold.form,PQgetvalue(rows,row,col_base+3),sizeof(hold.form));
            hold.has_mask=1;
        }else if(!PQgetisnull(rows,row,col_base+3) && PQgetlength(rows,row,col_base+3)==8){
            hold.mask=(uint64_t)col_i64(rows,row,col_base+3);
            hold.has_mask=1;
        }
        if(owner) hold.path=(uint8_t *)PQgetvalue(rows,row,col_base+1);
        else{
            hold.path=malloc((size_t)(hold.path_len?hold.path_len:1));
            memcpy(hold.path,PQgetvalue(rows,row,col_base+1),(size_t)hold.path_len);
        }
        if(each && standing && !PQgetisnull(rows,row,7)){
            hold.r=col_rating(rows,row,7);hold.matches=col_i64(rows,row,10);hold.stood=1;
        }
        lp_push(&out,hold);
    }
    if(owner)*owner=rows;
    else PQclear(rows);
    if(out.n>1)lp_sort(out.v,out.n,sizeof(Hold),hold_order);
    if(!each && standing && out.n)standings_of(pg,out.v,(int)out.n);
    *nout=(int)out.n;return out.v;
}
static Hold *holders(PGconn *pg,const lp_id *keys,int nkeys,int floor,int each,int standing,
                     const lp_id *required,int cap,int kinds,int *hub,int *nout){
    return holders_scoped(pg,keys,nkeys,floor,each,standing,required,cap,kinds,0,NULL,0,0,hub,nout);
}
Hold *holds_above(PGconn *pg,const lp_id *keys,int n,int floor,int each,int standing,int *nout){
    return holders(pg,keys,n,floor,each,standing,NULL,-1,3,NULL,nout);
}
Hold *holds_claims_above(PGconn *pg,const lp_id *keys,int n,int *nout){
    return holders(pg,keys,n,-1,0,1,NULL,-1,1,NULL,nout);
}
Hold *holds_pair(PGconn *pg,const lp_id *keys,int n,const lp_id *required,int standing,int *nout){
    return holders(pg,keys,n,-1,2,standing,required,-1,3,NULL,nout);
}
Hold *holds_both(PGconn *pg,const lp_id *keys,int n,const lp_id *required,int *nout){
    return holders(pg,keys,n,-1,1,1,required,-1,3,NULL,nout);
}
Hold *holds_any(PGconn *pg,const lp_id *keys,int n,int *nout){
    return holders(pg,keys,n,-1,2,0,NULL,-1,3,NULL,nout);
}
Hold *holds_capped(PGconn *pg,const lp_id *keys,int n,int cap,int standing,int kinds,int *hub,int *nout){
    memset(hub,0,sizeof(int)*2*(size_t)n);
    return holders_scoped(pg,keys,n,-1,1,standing,NULL,cap,kinds,0,NULL,0,0,hub,nout);
}
Hold *holds_endpoint(PGconn *pg,const lp_id *keys,int n,int cap,int standing,int kinds,int endpoint,int *hub,int *nout){
    if(hub)memset(hub,0,sizeof(int)*2*(size_t)n);
    return holders_scoped(pg,keys,n,-1,1,standing,NULL,cap,kinds,endpoint,NULL,0,0,hub,nout);
}
Hold *holds_ends_scoped(PGconn *pg,const lp_id *keys,int n,int cap,
                         const lp_id *witnesses,int nwitnesses,int scoped,int *hub,int *nout){
    if(hub)memset(hub,0,sizeof(int)*2*(size_t)n);
    /* Either endpoint, claim mask only. The exact opposite-end check
     * stays with the walker so a reflexive path cannot vote for itself. */
    return holders_scoped(pg,keys,n,-1,1,1,NULL,cap,1,3,witnesses,nwitnesses,scoped,hub,nout);
}
Hold *holds_trajectory_union(PGconn *pg,const lp_id *keys,int n,const lp_id *scope,int nscope,int scoped,int *nout){
    /* per_part=false and kinds=2 return each matching nonclaim once. */
    return holders_scoped(pg,keys,n,-1,2,0,NULL,-1,2,0,scope,nscope,scoped,NULL,nout);
}
Hold *holds_capped_scoped(PGconn *pg,const lp_id *keys,int n,int cap,int standing,int kinds,
                          const lp_id *witnesses,int nwitnesses,int scoped,int *hub,int *nout){
    if(hub)memset(hub,0,sizeof(int)*2*(size_t)n);
    return holders_scoped(pg,keys,n,-1,1,standing,NULL,cap,kinds,0,witnesses,nwitnesses,scoped,hub,nout);
}
void arg_form_mask(Args *args,const lp_mask256 *mask){
    int16_t bits[LP_MASK256_BITS];
    size_t n=0;
    if(mask)for(int bit=0;bit<LP_MASK256_BITS;bit++)
        if(mask->w[bit/LP_MASK_BITS] & (UINT64_C(1)<<(bit%LP_MASK_BITS))) bits[n++]=(int16_t)bit;
    if(n)arg_i16_array(args,bits,n);
    else arg_null(args);
}

void arg_form_bounds(Args *args,LpFormFilter filter,bool include_required){
    if(filter.min_tier>0)arg_i16(args,(int16_t)filter.min_tier);else arg_null(args);
    if(filter.max_tier>0)arg_i16(args,(int16_t)filter.max_tier);else arg_null(args);
    if(include_required)arg_form_mask(args,filter.required);
    arg_form_mask(args,filter.forbidden);
}

ForwardHolders forward_holders(PGconn *pg,const lp_id *keys,int n,int fan,
                               const lp_id *scope,int nscope,int scoped,int *hub,int kinds,LpFormFilter filter){
    ForwardHolders out={0};
    if(n<=0)return out;
    memset(hub,0,sizeof(int)*2*(size_t)n);
    if(scoped && (!scope || nscope<=0))return out;
    Args args={0};
    arg_ids(&args,keys,(size_t)n);
    arg_i64(&args,fan);
    if(scoped)arg_ids(&args,scope,(size_t)nscope);
    else arg_null(&args);
    arg_form_bounds(&args,filter,true);
    arg_i16(&args,(int16_t)kinds);
    PGresult *rows=db_call(pg,LP_SQL_FORWARD_HOLDERS,&args);
    args_free(&args);
    out.rows=unpack_holders(pg,rows,n,1,1,hub,&out.n,&out.owner);
    return out;
}
ForwardHolders elected_holders(PGconn *pg,const lp_id *ids,int n,
                                const lp_id *scope,int nscope,int scoped,LpFormFilter filter){
    ForwardHolders out={0};
    if(n<=0 || (scoped && (!scope || nscope<=0)))return out;
    Args args={0};
    arg_ids(&args,ids,(size_t)n);
    if(scoped)arg_ids(&args,scope,(size_t)nscope);
    else arg_null(&args);
    arg_i16(&args,(int16_t)(filter.min_tier>0?filter.min_tier:1));
    if(filter.max_tier>0)arg_i16(&args,(int16_t)filter.max_tier);else arg_null(&args);
    PGresult *rows=db_call(pg,LP_SQL_ELECTED_HOLDERS,&args);
    args_free(&args);
    out.rows=unpack_holders(pg,rows,n,1,1,NULL,&out.n,&out.owner);
    return out;
}
void forward_holders_free(ForwardHolders *out){
    for(size_t i=0;i<out->elected.n;i++)PQclear(out->elected.v[i]);
    lp_vec_free(&out->elected);
    lp_free(out->rows);
    PQclear(out->owner);
    *out=(ForwardHolders){0};
}
Hold *holds_relations_scoped(PGconn *pg,const lp_id *keys,int n,const lp_id *rel,
                              const lp_id *scope,int nscope,int scoped,int *nout){
    return holders_scoped(pg,keys,n,-1,1,1,rel,-1,1,0,scope,nscope,scoped,NULL,nout);
}
Hold *holds_both_scoped(PGconn *pg,const lp_id *keys,int n,const lp_id *with,
                        const lp_id *witnesses,int nwitnesses,int scoped,int *nout){
    return holders_scoped(pg,keys,n,-1,1,1,with,-1,3,0,witnesses,nwitnesses,scoped,NULL,nout);
}
Hold *holds_both_obs_scoped(PGconn *pg,const lp_id *keys,int n,const lp_id *with,int cap,
                            const lp_id *witnesses,int nwitnesses,int scoped,int *nout){
    return holders_scoped(pg,keys,n,-1,1,0,with,cap,2,0,witnesses,nwitnesses,scoped,NULL,nout);
}
static LpSalienceRow *read_salience(PGconn *pg,LpSqlId query,const lp_id *ids,int n,
                                     const lp_id *scope,int nscope,int scoped,const lp_id *variants,
                                     int nv,int64_t *variant_df,const lp_idmap *exclude,bool claim_endpoints,
                                     const unsigned *sentences,bool inline_windows,int *nout){
    *nout=0;
    if(!pg || !ids || n<=0 || nv<0 || (nv && (!variants || !variant_df)))return NULL;
    Args args={0};
    arg_ids(&args,ids,(size_t)n);
    /* SQL NULL admits all authorized testimony. A non-null empty
     * array excludes all of it, even when the caller has no ID buffer. */
    if(query!=LP_SQL_SALIENCE_DF){
        if(!scoped)arg_null(&args);
        else if(nscope<0 || (nscope && !scope)){
            args_free(&args); fputs("invalid salience witness scope\n",stderr); exit(2);
        }else arg_ids(&args,scope,(size_t)nscope);
    }
    if(query==LP_SQL_SALIENCE_WITH_VARIANTS || query==LP_SQL_SALIENCE_WITH_WINDOWS){
        arg_ids(&args,variants,(size_t)nv);
        arg_ids(&args,exclude?lp_idmap_keys(exclude):NULL,exclude?lp_idmap_count(exclude):0);
        arg_bool(&args,claim_endpoints);
        if(sentences) {
            int32_t *positions=lp_alloc((size_t)n*sizeof *positions);
            for(int i=0;i<n;i++){
                if(sentences[i]>INT32_MAX) {
                    lp_free(positions); args_free(&args);
                    fputs("sentence ordinal exceeds PostgreSQL int4 range\n",stderr); return NULL;
                }
                positions[i]=(int32_t)sentences[i];
            }
            arg_i32_array(&args,positions,(size_t)n);
            lp_free(positions);
            arg_bool(&args,inline_windows);
        }
    }
    PGresult *rows=db_call(pg,query,&args);
    args_free(&args);
    if(!rows)return NULL;
    int nr=PQntuples(rows);
    LpSalienceRow *out=nr==n+nv?calloc((size_t)n,sizeof *out):NULL;
    if(!out){ PQclear(rows);return NULL; }
    for(int i=0;i<nv;i++)variant_df[i]=-1;
    /* A repeated handle can have a different span lift at each position.
     * Neither ID equality alone nor physical result order identifies a row. */
    for(int r=0;r<nr;r++){
        int variant=nv && col_bool(rows,r,9);
        int ord=col_i32(rows,r,0);
        if(ord<=0 || ord>(variant?nv:n))goto invalid;
        int i=ord-1;
        const lp_id *id=col_id(rows,r,1);
        if(!lp_id_eq(id,variant?&variants[i]:&ids[i]))goto invalid;
        if(variant){
            if(variant_df[i]!=-1)goto invalid;
            variant_df[i]=col_i64(rows,r,3);
            if(variant_df[i]<0)goto invalid;
            continue;
        }
        if(out[i].ord)goto invalid;
        out[i].ord=ord;
        out[i].id=*id;
        out[i].tier=col_i16(rows,r,2);
        out[i].df=col_i64(rows,r,3);
        out[i].total=col_i64(rows,r,4);
        out[i].info_bits=col_f64(rows,r,5);
        out[i].span_lift=col_f64(rows,r,6);
        out[i].loss_contrast=col_f64(rows,r,7);
        out[i].salience=col_f64(rows,r,8);
    }
    PQclear(rows);
    *nout=n;
    return out;
invalid:
    free(out);PQclear(rows);return NULL;
}
LpSalienceRow *salience_with_variants_of(PGconn *pg,const lp_id *occ,int nocc,const lp_id *scope,int nscope,int scoped,
                                         const lp_id *variants,int nvariants,int64_t *variant_df,const lp_idmap *exclude,
                                         bool claim_endpoints,const unsigned *sentences,bool inline_windows,int *nout){
    LpSqlId query=sentences ? LP_SQL_SALIENCE_WITH_WINDOWS :
        (nvariants || exclude || claim_endpoints)?LP_SQL_SALIENCE_WITH_VARIANTS:LP_SQL_SALIENCE;
    return read_salience(pg,query,occ,nocc,scope,nscope,scoped,variants,nvariants,variant_df,exclude,claim_endpoints,sentences,inline_windows,nout);
}
LpSalienceRow *salience_of(PGconn *pg,const lp_id *occ,int nocc,const lp_id *scope,int nscope,int *nout){
    return salience_with_variants_of(pg,occ,nocc,scope,nscope,scope!=NULL,NULL,0,NULL,NULL,false,NULL,false,nout);
}
LpSalienceRow *salience_df_of(PGconn *pg,const lp_id *ids,int nids,int *nout){
    return read_salience(pg,LP_SQL_SALIENCE_DF,ids,nids,NULL,0,0,NULL,0,NULL,NULL,false,NULL,false,nout);
}
void holder_claim_counts_of(PGconn *pg,const lp_id *ids,int n,int64_t *claims_out){
    if(claims_out && n>0)memset(claims_out,0,sizeof(int64_t)*(size_t)n);
    if(!pg || !ids || n<=0 || !claims_out)return;
    Args args={0};
    arg_ids(&args,ids,(size_t)n);
    arg_i16(&args,-1);
    arg_i16(&args,1);
    arg_null(&args);
    arg_i16(&args,0);
    PGresult *rows=db_call(pg,LP_SQL_HOLDER_COUNTS,&args);
    int nr=PQntuples(rows);
    for(int r=0;r<nr;r++){
        int64_t ord=col_i64(rows,r,0);
        if(ord>=1 && ord<=n)claims_out[ord-1]=col_i64(rows,r,2);
    }
    PQclear(rows);args_free(&args);
}
void posting_stats_of(PGconn *pg,const lp_id *ids,int n,uint64_t *masks,uint8_t *has,LpPostingStats *counts){
    if(n<=0)return;
    Args args={0};
    arg_ids(&args,ids,(size_t)n);
    arg_bool(&args,masks || has);
    arg_bool(&args,counts!=NULL);
    PGresult *rows=db_call(pg,LP_SQL_POSTING_STATS,&args);
    args_free(&args);
    uint8_t *seen=lp_zalloc((size_t)n);
    if(PQntuples(rows)!=n)goto invalid;
    for(int r=0;r<n;r++){
        int ord=col_i32(rows,r,0);
        if(ord<1 || ord>n || seen[ord-1])goto invalid;
        int i=ord-1;
        seen[i]=1;
        int present=!PQgetisnull(rows,r,1);
        if(masks)masks[i]=present?(uint64_t)col_i64(rows,r,1):0;
        if(has)has[i]=(uint8_t)present;
        if(counts){
            if(PQgetisnull(rows,r,2)||PQgetisnull(rows,r,3)||PQgetisnull(rows,r,4))goto invalid;
            counts[i]=(LpPostingStats){col_i64(rows,r,2),col_i64(rows,r,3),col_f64(rows,r,4)};
        }
    }
    lp_free(seen);PQclear(rows);return;
invalid:
    lp_free(seen);PQclear(rows);
    fprintf(stderr,"laplace_posting_stats: invalid occurrence set or missing counts\n");
    exit(1);
}
void standings_ids_of(PGconn *pg,const lp_id *ids,int n,lp_rating *ratings,int64_t *matches,uint8_t *has){
    if(ratings && n>0)memset(ratings,0,sizeof(lp_rating)*(size_t)n);
    if(matches && n>0)memset(matches,0,sizeof(int64_t)*(size_t)n);
    if(has && n>0)memset(has,0,(size_t)n);
    if(!pg || !ids || n<=0)return;
    Args args={0};
    for(int begin=0;begin<n;){
        int amount=n-begin;if(amount>DB_ID_WINDOW)amount=DB_ID_WINDOW;
        args_reset(&args);arg_ids(&args,ids+begin,(size_t)amount);
        PGresult *rows=db_call(pg,LP_SQL_STANDINGS,&args);
        int nr=PQntuples(rows);
        for(int r=0;r<nr;r++){
            int64_t ord=col_i64(rows,r,0);
            if(ord>=1 && ord<=amount){
                int idx=begin+(int)ord-1;
                if(ratings)ratings[idx]=col_rating(rows,r,1);
                if(matches)matches[idx]=col_i64(rows,r,4);
                if(has)has[idx]=1;
            }
        }
        PQclear(rows);begin+=amount;
    }
    args_free(&args);
}
long holds_count(PGconn *pg,const lp_id *keys,int n,int kind){
    if(!n)return 0;Args args={0};arg_ids(&args,keys,(size_t)n);arg_i16(&args,(int16_t)kind);
    PGresult *rows=db_call(pg,LP_SQL_CONTAINERS_COUNT,&args);
    long count=(long)col_i64(rows,0,0);PQclear(rows);args_free(&args);return count;
}

/* Up the container index to the files inside PostgreSQL (laplace_held_closure).
 * Deduplicates (parent, child) edges in vertex order and projects seed hub flags
 * and node/edge arrays onto HeldUp. */
void held_up(PGconn *pg,const lp_id *keys,int nkeys,int by,int cap,int32_t max_nodes,HeldUp *out){
    memset(out,0,sizeof *out);
    if(nkeys<=0)return;
    Args args={0};
    arg_ids(&args,keys,(size_t)nkeys);
    arg_i16(&args,(int16_t)by);
    arg_i64(&args,(int64_t)cap);
    /* A simple chain has fewer edges than nodes. max_nodes therefore
     * also bounds its depth without introducing a second horizon. */
    arg_i32(&args,max_nodes);
    arg_i32(&args,max_nodes);
    PGresult *rows=db_call(pg,LP_SQL_HELD_CLOSURE,&args);
    args_free(&args);
    int nr=PQntuples(rows);
    if(nr>0){
        out->n=(size_t)nr;
        out->node=calloc(out->n,sizeof *out->node);
        out->cut=col_bool(rows,0,13)?1:0;
        out->levels=col_i32(rows,0,14);
        lp_strmap *pairs=lp_strmap_sized(1);
        size_t ecap=0,ac=64;
        int32_t *cidx=malloc(ac*sizeof *cidx);
        int16_t *csaid=malloc(ac*sizeof *csaid);
        for(int row=0;row<nr;row++){
            int32_t pidx=col_i32(rows,row,0);
            if(pidx<0 || (size_t)pidx>=out->n)continue;
            out->node[pidx].id=*col_id(rows,row,1);
            out->node[pidx].keys=(uint64_t)col_i64(rows,row,3);
            out->node[pidx].file=col_bool(rows,row,4)?1:0;
            if(col_bool(rows,row,6) && col_i32(rows,row,8)==0 && pidx<64)
                out->hub|=1ull<<(uint32_t)pidx;
            size_t nc=col_i32_array(rows,row,9,cidx,ac);
            if(nc>ac){
                ac=nc;
                cidx=realloc(cidx,ac*sizeof *cidx);
                csaid=realloc(csaid,ac*sizeof *csaid);
                nc=col_i32_array(rows,row,9,cidx,ac);
            }
            col_i16_array(rows,row,10,csaid,ac);
            for(size_t k=0;k<nc;k++){
                if(cidx[k]<0 || (size_t)cidx[k]>=out->n)continue;
                uint64_t key=((uint64_t)(uint32_t)pidx<<32)|(uint64_t)(uint32_t)cidx[k];
                bool added;
                lp_strmap_put(pairs,&key,sizeof key,&added);
                if(added){
                    lp_reserve((void **)&out->edge,&ecap,out->ne+1,sizeof *out->edge);
                    out->edge[out->ne++]=(HeldEdge){(uint32_t)pidx,(uint32_t)cidx[k],(uint8_t)csaid[k]};
                }
            }
        }
        free(cidx);free(csaid);lp_strmap_free(pairs);
    }
    PQclear(rows);
}
void held_up_free(HeldUp *u){free(u->node);free(u->edge);memset(u,0,sizeof *u);}
HeldFile *held_in(PGconn *pg,const lp_id *trunk,const lp_id *keys,int nkeys,int64_t cap,int64_t max_nodes,
                  uint64_t *hubs,int *levels,int *cut,size_t *nout){
    return held_in_scoped(pg,trunk,trunk?1:0,trunk!=NULL,keys,nkeys,cap,max_nodes,hubs,levels,cut,nout);
}
HeldFile *held_in_scoped(PGconn *pg,const lp_id *scope,int nscope,int scoped,
                  const lp_id *keys,int nkeys,int64_t cap,int64_t max_nodes,
                  uint64_t *hubs,int *levels,int *cut,size_t *nout){
    *nout=0;*hubs=0;*levels=0;*cut=0;
    if(nkeys<=0)return NULL;
    Args args={0};arg_ids(&args,keys,(size_t)nkeys);
    if(!scoped)arg_null(&args);
    else if(nscope<=0 || !scope){ args_free(&args);return NULL; }
    else arg_ids(&args,scope,(size_t)nscope);
    arg_i64(&args,(int64_t)cap);arg_i64(&args,(int64_t)max_nodes);
    PGresult *rows=db_call(pg,LP_SQL_HELD_FILES,&args);
    lp_vec(HeldFile) out={0};
    for(int row=0;row<PQntuples(rows);row++){
        *hubs|=(uint64_t)col_i64(rows,row,2);
        int depth=(int)col_i64(rows,row,3); if(depth>*levels)*levels=depth;
        *cut|=col_bool(rows,row,4);
        if(PQgetisnull(rows,row,0))continue;
        HeldFile held={.file=*col_id(rows,row,0),.unit=*col_id(rows,row,5),.keys=(uint64_t)col_i64(rows,row,1),
                       .length=col_i64(rows,row,6),.tier=(int)col_i64(rows,row,8)};
        /* counts: a binary int8[] of one dimension, each element its length then its value */
        const uint8_t *a=(const uint8_t *)PQgetvalue(rows,row,7);int bytes=PQgetlength(rows,row,7);
        if(bytes>=20 && lp_be(a,4)==1){
            size_t elements=(size_t)lp_be(a+12,4),at=20;
            for(size_t k=0;k<elements && k<64 && at+12<=(size_t)bytes;k++,at+=12)held.count[k]=lp_be(a+at+4,8);
        }
        lp_push(&out,held);
    }
    PQclear(rows);args_free(&args);*nout=out.n;return out.v;
}
