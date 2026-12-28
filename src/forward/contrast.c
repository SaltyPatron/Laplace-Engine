#include "contrast.h"
#include <stdlib.h>
#include <string.h>

/* Exact occurrence alignment. Preserve equal ends and use Hirschberg's
 * linear-space LCS on the interior. Ties use the earliest split. */
static void lengths(const lp_id *a, size_t m, const lp_id *b, size_t n,
                    bool reverse, size_t *row){
    memset(row,0,(n+1)*sizeof *row);
    for(size_t i=0;i<m;i++){
        size_t diag=0;
        for(size_t j=0;j<n;j++){
            size_t prior=row[j+1];
            if(lp_id_eq(a+(reverse?m-i-1:i), b+(reverse?n-j-1:j))) row[j+1]=diag+1;
            else if(row[j]>prior) row[j+1]=row[j];
            diag=prior;
        }
    }
}

static void align_path(const lp_id *a, size_t m, const lp_id *b, size_t n,
                       size_t offset, size_t *match, size_t *fwd, size_t *rev){
    while(m && n && lp_id_eq(a,b)){
        *match++=offset++; a++; b++; m--; n--;
    }
    while(m && n && lp_id_eq(a+m-1,b+n-1)){
        m--; n--; match[m]=offset+n;
    }
    if(!m || !n) return;
    if(m==1){
        for(size_t j=0;j<n;j++) if(lp_id_eq(a,b+j)){ match[0]=offset+j; break; }
        return;
    }
    size_t half=m/2, best=0, split=0;
    lengths(a,half,b,n,false,fwd);
    lengths(a+half,m-half,b,n,true,rev);
    for(size_t j=0;j<=n;j++){
        size_t score=fwd[j]+rev[n-j];
        if(score>best){ best=score; split=j; }
    }
    if(!best) return;
    align_path(a,half,b,split,offset,match,fwd,rev);
    align_path(a+half,m-half,b+split,n-split,offset+split,match+half,fwd,rev);
}

/* Only conserved occurrences separate factors. Changes with no common
 * separator remain one block. Never infer independent effects inside it. */
static void factorize(const LpObservation *o, size_t n, LpContrast *r){
    size_t ref=0;
    for(size_t i=1;i<n;i++){
        if(o[i].n<o[ref].n || (o[i].n==o[ref].n && o[i].n &&
           memcmp(o[i].path,o[ref].path,o[i].n*sizeof(lp_id))<0)) ref=i;
    }
    const size_t m=o[ref].n;
    size_t **map=lp_zalloc(n*sizeof *map);
    size_t *start=lp_zalloc(n*sizeof *start);
    for(size_t i=0;i<n;i++){
        map[i]=lp_alloc((m+1)*sizeof **map);
        for(size_t j=0;j<m;j++) map[i][j]=SIZE_MAX;
        map[i][m]=o[i].n;
        size_t *fwd=lp_alloc((o[i].n+1)*sizeof *fwd), *rev=lp_alloc((o[i].n+1)*sizeof *rev);
        align_path(o[ref].path,m,o[i].path,o[i].n,0,map[i],fwd,rev);
        lp_free(fwd); lp_free(rev);
    }
    lp_vec(LpFactor) factors={0};
    for(size_t j=0;j<=m;j++){
        bool common=true, gap=false;
        for(size_t i=0;i<n;i++){
            if(map[i][j]==SIZE_MAX){ common=false; break; }
            if(map[i][j]!=start[i]) gap=true;
        }
        if(!common) continue;
        if(gap){
            LpFactor f={.rows=lp_alloc(n*sizeof *f.rows),.alternative=SIZE_MAX,.control=SIZE_MAX};
            lp_strmap *values=lp_strmap_sized(sizeof(size_t));
            for(size_t i=0;i<n;i++){
                size_t end=map[i][j], len=end-start[i];
                const void *key=len?(const void *)(o[i].path+start[i]):(const void *)"";
                size_t value=lp_strmap_put(values,key,len*sizeof(lp_id),NULL);
                f.rows[i]=(LpVariant){start[i],end,value};
            }
            f.levels=lp_strmap_count(values);
            lp_strmap_free(values);
            if(f.levels>1) lp_push(&factors,f);
            else lp_free(f.rows);
        }
        for(size_t i=0;i<n;i++) start[i]=map[i][j]+1;
    }
    for(size_t i=0;i<n;i++) lp_free(map[i]);
    lp_free(map); lp_free(start);
    r->n=factors.n;
    r->factors=factors.v;
}

/* Compare all actually witnessed settings, without enumerating missing
 * combinations or assuming binary factors, monotonicity or independence. */
LpContrast lp_contrast(const LpObservation *o, size_t n){
    LpContrast r={.success=SIZE_MAX,.combinations=1};
    if(!n) return r;
    factorize(o,n,&r);
    for(size_t j=0;j<r.n;j++){
        if(r.combinations>SIZE_MAX/r.factors[j].levels){ r.overflow=true; break; }
        r.combinations*=r.factors[j].levels;
    }
    lp_strmap *cells=lp_strmap_sized(sizeof(unsigned));
    size_t *key=lp_alloc((r.n?r.n:1)*sizeof *key);
    for(size_t i=0;i<n;i++){
        for(size_t j=0;j<r.n;j++) key[j]=r.factors[j].rows[i].value;
        bool fresh;
        unsigned *bits=lp_strmap_get(cells,key,r.n*sizeof *key,&fresh);
        *bits=(fresh?0:*bits)|o[i].evidence;
        if(o[i].evidence==LP_POSITIVE && r.success==SIZE_MAX) r.success=i;
    }
    for(size_t k=0;k<lp_strmap_count(cells);k++){
        unsigned bits=*(unsigned *)lp_strmap_at(cells,k);
        if(bits) r.observed++;
        if(bits==LP_POSITIVE) r.wins++;
        if(bits==LP_CONFLICT) r.conflicts++;
    }
    r.complete=!r.overflow && r.observed==r.combinations && !r.conflicts;
    /* A mixed-radix successor finds a missing cell in at most observed+1
     * probes even when the product itself overflows. No synthetic result. */
    if(r.n && !r.conflicts && !r.complete){
        memset(key,0,r.n*sizeof *key);
        for(;;){
            const unsigned *v=lp_strmap_lookup(cells,key,r.n*sizeof *key);
            if(!v || !*v){ r.missing=key; key=NULL; break; }
            size_t j=0;
            while(j<r.n && ++key[j]==r.factors[j].levels) key[j++]=0;
            if(j==r.n) break;
        }
    }
    lp_free(key); lp_strmap_free(cells);
    if(!r.complete || !r.wins || !r.n) return r;
    for(size_t j=0;j<r.n;j++) r.factors[j].sufficient=true;
    for(size_t i=0;i<n;i++){
        if(!o[i].evidence) continue;
        size_t changes=0, changed=0;
        for(size_t j=0;j<r.n;j++){
            LpFactor *f=r.factors+j;
            if(f->rows[i].value!=f->rows[r.success].value){
                changes++; changed=j;
                if(o[i].evidence==LP_POSITIVE && f->alternative==SIZE_MAX) f->alternative=i;
            }else if(o[i].evidence==LP_NEGATIVE) f->sufficient=false;
        }
        if(changes==1 && o[i].evidence==LP_NEGATIVE && r.factors[changed].control==SIZE_MAX)
            r.factors[changed].control=i;
    }
    size_t matching=r.combinations;
    for(size_t j=0;j<r.n;j++){
        if(r.factors[j].alternative!=SIZE_MAX) continue;
        r.required++;
        matching/=r.factors[j].levels;
    }
    r.jointly_sufficient=r.required && matching==r.wins;
    return r;
}

bool lp_contrast_propose(const LpContrast *r, const LpObservation *o,
                         size_t n, LpContrastSpan emit, void *ctx){
    if(!r->missing || !r->observed || !n || !emit) return false;
    /* Conserved runs are identical in every row. Each variable run comes
     * verbatim from one row at the requested level, including empty runs. */
    size_t at=0;
    for(size_t j=0;j<r->n;j++){
        const LpVariant *v=r->factors[j].rows;
        size_t src=0;
        while(src<n && v[src].value!=r->missing[j]) src++;
        if(src==n) return false;
        if(at<v[0].first) emit(ctx,0,at,v[0].first);
        if(v[src].first<v[src].end) emit(ctx,src,v[src].first,v[src].end);
        at=v[0].end;
    }
    if(at<o[0].n) emit(ctx,0,at,o[0].n);
    return true;
}

void lp_contrast_free(LpContrast *r){
    for(size_t j=0;j<r->n;j++) lp_free(r->factors[j].rows);
    lp_free(r->factors);
    lp_free(r->missing);
    *r=(LpContrast){0};
}
