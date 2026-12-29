#include "engine_abi.h"
#include <stdlib.h>

_Static_assert(sizeof(LpEngineForm)==16 && sizeof(LpEngineFormMatch)==40,"form ABI");

/* Geometry orders candidates for display only. No normalization or inferred
 * equivalence of neighboring scalars enters their content identity. */
static int order_forms(const void *pa,const void *pb){
    const LpEngineFormMatch *a=pa,*b=pb;
    if(a->edits!=b->edits)return a->edits-b->edits;
    if(a->break_edits!=b->break_edits)return a->break_edits-b->break_edits;
    if(a->frechet!=b->frechet)return a->frechet<b->frechet?-1:1;
    if(a->hilbert_gap!=b->hilbert_gap)return a->hilbert_gap<b->hilbert_gap?-1:1;
    if(a->witnesses!=b->witnesses)return a->witnesses>b->witnesses?-1:1;
    return a->ordinal-b->ordinal;
}

int32_t lp_engine_rank_forms(const lp_coord *points,const uint32_t *flags,int32_t size,
    const LpEngineForm *forms,int32_t count,LpEngineFormMatch *out){
    if(!points || !flags || !forms || !out || size<1 || count<1)return -1;
    int32_t end=0;
    for(int32_t i=0;i<count;i++){
        if(forms[i].offset!=end || forms[i].length<1 || forms[i].length>size-end)return -1;
        end+=forms[i].length;
    }
    if(end!=size)return -1;
    double *curves=calloc((size_t)size,8*sizeof(double));
    if(!curves)return -1;
    double *breaks=curves+4*(size_t)size;
    for(size_t i=0;i<(size_t)size;i++){
        lp_coord_xyzm(points+i,curves+4*i);
        /* Zero-tolerance EDR compares the native break-property words for
         * equality. Their integer encoding is never a geometric distance. */
        breaks[4*i]=flags[i];
    }
    uint64_t anchor=0;
    int32_t kept=0;
    size_t n=(size_t)forms[0].length;
    for(int32_t i=0;i<count;i++){
        const LpEngineForm *f=forms+i;
        size_t m=(size_t)f->length, offset=4*(size_t)f->offset;
        lp_coord center;
        lp_coord_centroid(points+f->offset,m,&center);
        uint64_t key=lp_hilbert4(&center);
        if(!i){anchor=key;continue;}
        size_t edits=lp_edr4(curves,n,curves+offset,m,0);
        if(!edits)continue;
        out[kept++]=(LpEngineFormMatch){
            .ordinal=i-1,.edits=(int32_t)edits,.witnesses=f->witnesses,
            .frechet=lp_frechet4(curves,n,curves+offset,m),
            .hilbert_gap=key>anchor?key-anchor:anchor-key,
            .break_edits=(int32_t)lp_edr4(breaks,n,breaks+offset,m,0)
        };
    }
    free(curves);
    qsort(out,(size_t)kept,sizeof *out,order_forms);
    return kept;
}
