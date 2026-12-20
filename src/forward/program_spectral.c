/* The forward field is an undirected graph. Several independent
 * observations of a pair combine in traversal order before sorting.
 * Never materialize the square of the number of reached entities. */
#include "program_internal.h"
#include <limits.h>

void lp_spectral_edge(lp_strmap *pairs,int a,int b,double contribution){
    if (a==b || !(contribution>0.0)) return;
    uint32_t pair[2]={(uint32_t)(a<b?a:b),(uint32_t)(a<b?b:a)};
    bool fresh;
    double *w=lp_strmap_get(pairs,pair,sizeof pair,&fresh);
    /* Preserve the existing reduction order and rounding. When subtracting
     * from 1 erases both inputs, use the equivalent a + (1-a)b form. */
    double prior=fresh ? 0.0 : *w, add=lp_clamp01(contribution);
    double combined=lp_cond_parallel(prior,add);
    *w=combined>0.0 ? combined : prior+(1.0-prior)*add;
}

static int edge_order(const void *left,const void *right){
    const lp_affinity_edge *a=left,*b=right;
    if (a->a!=b->a) return a->a<b->a ? -1 : 1;
    return a->b==b->b ? 0 : a->b<b->b ? -1 : 1;
}

static uint32_t root_of(uint32_t *parent,uint32_t i){
    while (parent[i]!=i) {
        parent[i]=parent[parent[i]];
        i=parent[i];
    }
    return i;
}

/* nodes stores the prompt mass by ID in stable insertion order. Consume
 * both scratch maps, including on a field too small for an eigenpair. */
void lp_spectral_solve(State *st,lp_idmap *nodes,lp_strmap *pairs){
    size_t count=lp_strmap_count(pairs), nr=lp_idmap_count(nodes);
    lp_affinity_edge *edges=lp_alloc(count*sizeof *edges);
    uint32_t *compact=lp_zalloc(nr*sizeof *compact);
    for (size_t i=0;i<count;i++) {
        uint32_t pair[2];
        memcpy(pair,lp_strmap_key(pairs,i,NULL),sizeof pair);
        edges[i]=(lp_affinity_edge){pair[0],pair[1],*(double *)lp_strmap_at(pairs,i)};
        compact[pair[0]]=compact[pair[1]]=1;
    }
    lp_strmap_free(pairs);
    /* Only degree zero makes D^(-1/2) undefined. Include every positive
     * degree, even a single weak link. Spectra requires 1 <= k <= n-2. */
    int n=0;
    for (size_t i=0;i<nr;i++) if (compact[i]) compact[i]=(uint32_t)++n;
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out,"[TIME] spectral candidates=%zu connected=%d edges=%zu\n",nr,n,count);
    if (n<3) { lp_free(compact); lp_free(edges); lp_idmap_free(nodes); return; }
    uint32_t *parent=lp_alloc((size_t)n*sizeof *parent);
    for (int i=0;i<n;i++) parent[i]=(uint32_t)i;
    int components=n;
    for (size_t i=0;i<count;i++) {
        edges[i].a=compact[edges[i].a]-1;
        edges[i].b=compact[edges[i].b]-1;
        uint32_t a=root_of(parent,edges[i].a), b=root_of(parent,edges[i].b);
        if (a!=b) { parent[a>b?a:b]=a>b?b:a; components--; }
    }
    if (count>1) lp_sort(edges,count,sizeof *edges,edge_order);
    SpectralField *sf=&st->spectral;
    int k=n-2 < LP_SPEC_FEATURES ? n-2 : LP_SPEC_FEATURES;
    double *Y=lp_alloc((size_t)n*(size_t)k*sizeof *Y);
    if (lp_program_cli_times && st->trace_out) {
        fprintf(st->trace_out,"[TIME] spectral solve start components=%d modes=%d\n",components,k);
        fflush(st->trace_out);
    }
    double started=lp_program_cli_times && st->trace_out ? now() : 0.0;
    int rc=lp_eigenmap_edges(edges,count,(size_t)n,(size_t)k,Y,sf->lambda);
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out,"[TIME] spectral components=%d modes=%d solve=%.1fms rc=%d\n",components,k,(now()-started)*1000.0,rc);
    lp_free(edges);
    /* The normalized Laplacian has one null direction per connected
     * component. Native omits one. A small positive eigenvalue is not
     * evidence of disconnection. Never use a partial or failed solve. */
    int mode=components-1;
    if (rc || (mode<k && !(sf->lambda[mode]>0.0))) {
        st->spectral_error=rc ? rc : -3;
        lp_free(Y); lp_free(parent); lp_free(compact); lp_idmap_free(nodes);
        return;
    }
    sf->Y=Y; sf->n=n; sf->k=k;
    sf->idx_of=lp_idmap_new();
    sf->fiedler_mode=mode<k ? mode : -1;
    sf->fiedler_gap=mode<k ? sf->lambda[mode] : 0.0;
    for (size_t i=0;i<nr;i++) {
        if (!compact[i]) continue;
        uint32_t ix=compact[i]-1;
        size_t slot=lp_idmap_put(sf->idx_of,lp_idmap_key(nodes,i),NULL);
        *lp_idmap_value(sf->idx_of,slot)=root_of(parent,ix);
        double aw=*(double *)lp_idmap_at(nodes,i);
        if (mode>=k || !(aw>0.0)) continue;
        double u=Y[(size_t)ix*(size_t)k+(size_t)mode];
        if (u>1e-9) sf->basin_pos+=aw;
        else if (u < -1e-9) sf->basin_neg+=aw;
    }
    sf->dom_basin=sf->basin_pos>=sf->basin_neg ? 1.0 : -1.0;
    sf->ready=1;
    lp_free(parent); lp_free(compact); lp_idmap_free(nodes);
}
