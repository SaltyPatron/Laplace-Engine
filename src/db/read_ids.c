/* Connection-owned exact-ID reads over the shared Native PostgreSQL owner. */
#include "engine.h"
#include "laplace/highway.h"
#include <stdlib.h>
#include <string.h>

int hold_order(const void *a, const void *b){
    const Hold *x = a, *y = b; int c = memcmp(x->entity.b, y->entity.b, 16);
    return c ? c : x->src != y->src ? (x->src < y->src ? -1 : 1) : 0;
}
void tiers_of(PGconn *pg,const lp_id *ids,int n,int *tiers){
    if(n<=0)return;
    lp_idmap *wanted=lp_idmap_new();
    for(int i=0;i<n;i++){
        tiers[i]=lp_tier0_codepoint(T0,ids+i)>=0?0:-1;
        if(tiers[i]<0)lp_idmap_put(wanted,ids+i,NULL);
    }
    size_t count=lp_idmap_count(wanted);int *found=malloc(sizeof(int)*(count?count:1));
    for(size_t i=0;i<count;i++)found[i]=-1;Args args={0};
    for(size_t at=0;at<count;){
        size_t amount=count-at;if(amount>DB_ID_WINDOW)amount=DB_ID_WINDOW;
        args_reset(&args);arg_ids(&args,lp_idmap_keys(wanted)+at,amount);
        PGresult *rows=db_call(pg,LP_SQL_ENTITIES_TIER,&args);
        for(int row=0;row<PQntuples(rows);row++)found[at+(size_t)col_i64(rows,row,0)-1]=(int)col_i16(rows,row,1);
        PQclear(rows);at+=amount;
    }
    for(int i=0;i<n;i++)if(tiers[i]<0)tiers[i]=found[lp_idmap_find(wanted,ids+i)];
    args_free(&args);free(found);lp_idmap_free(wanted);
}
int tier_max(PGconn *pg,const lp_id *ids,int n){
    if(n<=0)return -1;
    int maximum=-1,*tiers=malloc(sizeof(int)*(size_t)n);tiers_of(pg,ids,n,tiers);
    for(int i=0;i<n;i++)if(tiers[i]>maximum)maximum=tiers[i];
    free(tiers);return maximum;
}

/* Stored paths share the extension's exact-ID reader with presence, text,
 * export and managed consumers. The ordinal maps every duplicate occurrence
 * back to the caller; storage partition names never cross this boundary. */
Hold *paths_of(PGconn *pg,const lp_id *ids,int n,int *nout){
    return paths_into_reader(pg,NULL,ids,n,nout);
}
Hold *paths_into_reader(PGconn *pg,Reader *reader,const lp_id *ids,int n,int *nout){
    lp_vec(Hold) bag={0};Args args={0};
    for(int at=0;at<n;){
        int amount=n-at;if(amount>DB_ID_WINDOW)amount=DB_ID_WINDOW;
        args_reset(&args);arg_ids(&args,ids+at,(size_t)amount);
        PGresult *rows=db_call(pg,LP_SQL_PHYSICALITIES,&args);
        for(int row=0;row<PQntuples(rows);row++){
            Hold x={0};x.src=at+(int)col_i64(rows,row,3)-1;x.entity=*col_id(rows,row,0);
            x.tier=(int)col_i16(rows,row,4);x.path_len=PQgetlength(rows,row,1);
            x.form=col_mask256(rows,row,2);x.has_mask=1;
            if(reader)reader_store_path(reader,&x.entity,col_path(rows,row,1),x.form);
            x.path=malloc((size_t)(x.path_len?x.path_len:1));memcpy(x.path,PQgetvalue(rows,row,1),(size_t)x.path_len);
            x.claim=(uint8_t)((x.form.w[0]>>LP_KIND_CLAIM)&1);lp_push(&bag,x);
        }
        PQclear(rows);at+=amount;
    }
    args_free(&args);if(bag.n>1)lp_sort(bag.v,(size_t)bag.n,sizeof(Hold),hold_order);
    *nout=bag.n;return bag.v;
}
/* A path's ends without the path: its first and last vertices (a path of one vertex is both) and its length, runs
 * written out, read where the path is, so a long composition's shape crosses the socket in a few dozen bytes. */
Ends *ends_of(PGconn *pg,const lp_id *ids,size_t n,size_t *nout){
    lp_vec(Ends) bag={0};Args args={0};
    for(size_t at=0;at<n;){
        size_t amount=n-at;if(amount>DB_ID_WINDOW)amount=DB_ID_WINDOW;
        args_reset(&args);arg_ids(&args,ids+at,amount);
        PGresult *rows=db_call(pg,LP_SQL_PATH_ENDPOINTS,&args);
        for(int row=0;row<PQntuples(rows);row++){
            Ends e;e.src=at+(size_t)col_i64(rows,row,0)-1;e.entity=*col_id(rows,row,1);
            e.first=*col_id(rows,row,2);e.last=*col_id(rows,row,3);e.length=col_i64(rows,row,4);
            lp_push(&bag,e);
        }
        PQclear(rows);at+=amount;
    }
    args_free(&args);*nout=bag.n;return bag.v;
}
/* Canonical Tier-0 and Highway coordinates remain mmap reads. Only misses cross the socket;
 * request ordinals distribute each coordinate back to every occurrence. */
void coords_of(PGconn *pg,const lp_id *ids,int n,double *out,uint8_t *has){
    (void)coords_bounded(pg,ids,n,out,has,UINT64_MAX,NULL);
}
int coords_bounded(PGconn *pg,const lp_id *ids,int n,double *out,uint8_t *has,uint64_t budget,uint64_t *returned){
    if(n<=0)return 0;
    memset(has,0,(size_t)n);
    const lp_highway *highway=lp_highway_map(NULL);
    lp_idmap *wanted=lp_idmap_new();
    for(int i=0;i<n;i++){
        int64_t cp=lp_tier0_codepoint(T0,ids+i);
        if(cp>=0){lp_ref atom=lp_ref_atom(T0,(uint32_t)cp);lp_coord_xyzm(&atom.c,out+4*(size_t)i);has[i]=1;}
        else {
            const lp_tier0_record *cached=lp_highway_find(highway,ids+i);
            if(cached){lp_coord coord;memcpy(coord.m,cached->m,sizeof coord.m);lp_coord_xyzm(&coord,out+4*(size_t)i);has[i]=1;}
            else lp_idmap_put(wanted,ids+i,NULL);
        }
    }
    size_t count=lp_idmap_count(wanted);
    size_t probes=(count+DB_ID_WINDOW-1)/DB_ID_WINDOW;
    if(probes>budget){
        lp_idmap_free(wanted);
        memset(has,0,(size_t)n);
        return -1;
    }
    double *coords=malloc(sizeof(double)*4*(count?count:1));
    uint8_t *found=calloc(count?count:1,1);Args args={0};
    for(size_t at=0;at<count;){
        size_t amount=count-at;if(amount>DB_ID_WINDOW)amount=DB_ID_WINDOW;
        args_reset(&args);arg_ids(&args,lp_idmap_keys(wanted)+at,amount);
        PGresult *rows=db_call(pg,LP_SQL_ENTITY_POINTS,&args);
        if(returned)*returned+=(uint64_t)PQntuples(rows);
        for(int row=0;row<PQntuples(rows);row++){
            size_t index=at+(size_t)col_i64(rows,row,0)-1;
            for(int d=0;d<4;d++)coords[index*4+(size_t)d]=col_f64(rows,row,d+2);
            found[index]=1;
        }
        PQclear(rows);at+=amount;
    }
    for(int i=0;i<n;i++)if(!has[i]){
        int64_t index=lp_idmap_find(wanted,ids+i);
        if(index>=0 && found[index]){memcpy(out+4*(size_t)i,coords+4*(size_t)index,4*sizeof(double));has[i]=1;}
    }
    args_free(&args);free(coords);free(found);lp_idmap_free(wanted);
    return (int)probes;
}

void standings_of_ids(PGconn *pg,const lp_id *ids,int n,const lp_id *witnesses,int nwitnesses,int scoped,
                      lp_rating *out_r,int64_t *out_matches,uint8_t *has){
    standings_into_reader(pg,NULL,ids,n,witnesses,nwitnesses,scoped,out_r,out_matches,has);
}
void standings_into_reader(PGconn *pg,Reader *reader,const lp_id *ids,int n,
                           const lp_id *witnesses,int nwitnesses,int scoped,
                           lp_rating *out_r,int64_t *out_matches,uint8_t *has){
    if(n<=0)return;
    lp_rating stock=lp_rating_stock();
    for(int i=0;i<n;i++){
        if(out_r)out_r[i]=stock;
        if(out_matches)out_matches[i]=0;
        if(has)has[i]=0;
    }
    if(!pg || (scoped && (!witnesses || nwitnesses<=0)))return;
    lp_idmap *wanted=lp_idmap_sized(sizeof(int));
    int *links=malloc(sizeof(int)*(size_t)n);
    for(int i=n-1;i>=0;i--){
        bool fresh;size_t at=lp_idmap_put(wanted,&ids[i],&fresh);
        int *head=lp_idmap_at(wanted,at);if(fresh)*head=-1;
        links[i]=*head;*head=i;
    }
    Args args={0};size_t total=lp_idmap_count(wanted);
    for(size_t begin=0;begin<total;){
        size_t amount=total-begin;if(amount>DB_ID_WINDOW)amount=DB_ID_WINDOW;
        args_reset(&args);arg_ids(&args,lp_idmap_keys(wanted)+begin,amount);
        if(scoped)arg_ids(&args,witnesses,(size_t)nwitnesses);
        LpSqlId sql=scoped?LP_SQL_STANDINGS_SCOPED:LP_SQL_STANDINGS;
        if(reader){
            lp_vec(lp_id) missing={0};
            for(size_t i=begin;i<begin+amount;i++){
                const lp_id *id=lp_idmap_key(wanted,i);
                if(reader_needs_path(reader,id))lp_push(&missing,*id);
            }
            if(missing.n){
                if(!scoped)arg_null(&args);
                arg_ids(&args,missing.v,missing.n);
                sql=LP_SQL_BRIDGE_EVIDENCE;
            }
            lp_vec_free(&missing);
        }
        PGresult *rows=db_call(pg,sql,&args);
        for(int row=0;row<PQntuples(rows);row++){
            if(sql==LP_SQL_BRIDGE_EVIDENCE && PQgetisnull(rows,row,0)){
                reader_store_path(reader,col_id(rows,row,5),col_path(rows,row,6),col_mask256(rows,row,7));
                continue;
            }
            size_t at=begin+(size_t)col_i64(rows,row,0)-1;
            if(at>=total)continue;
            lp_rating r=col_rating(rows,row,1);
            int64_t matches=col_i64(rows,row,4);
            for(int i=*(int *)lp_idmap_at(wanted,at);i>=0;i=links[i]){
                if(out_r)out_r[i]=r;
                if(out_matches)out_matches[i]=matches;
                if(has)has[i]=1;
            }
        }
        PQclear(rows);begin+=amount;
    }
    args_free(&args);free(links);lp_idmap_free(wanted);
}

void holds_free(Hold *h, int n){ if (!h) return; for (int i = 0; i < n; i++) free(h[i].path); free(h); }
