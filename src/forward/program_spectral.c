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

void lp_spectral_field_free(SpectralField *sf){
    if (!sf) return;
    lp_idmap_free(sf->idx_of);
    lp_free(sf->Y);
    memset(sf, 0, sizeof *sf);
}

void lp_spectral_field_build(State *st, const Field *fd){
    if (!st) return;
    lp_spectral_field_free(&st->spectral);
    if (!fd || fd->n <= 0) return;

    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    if (!fw) { st->spectral_error=-1; return; }
    lp_idmap *raw_map=lp_idmap_sized(sizeof(double));

    for (int j = 0; j < st->nocc; j++) {
        if (!st->composed[j] || !(st->role[j] > 0.0)) continue;
        if (!bit_test(&st->open, j)) continue;
        bool fresh = false;
        double *mass=lp_idmap_get(raw_map,&st->occ[j],&fresh);
        *mass=fresh ? st->role[j] : lp_cond_parallel(*mass,st->role[j]);
    }

    if (fd->n > 0) {
        const Cell **sorted = lp_alloc(sizeof *sorted * (size_t)fd->n);
        lp_layer_sort_cells(st, fd, sorted);
        for (int i = 0; i < fd->n; i++) {
            const Cell *x = sorted[i];
            if (x->hub || !(x->force > 0.0)) continue;
            if (lp_id_eq(&x->id, &st->prompt) || lp_id_eq(&x->id, &st->handle)) continue;
            if (st->nocc > 1 && lp_tier0_codepoint(T0, &x->id) >= 0) continue;
            lp_idmap_put(raw_map,&x->id,NULL);
        }
        lp_free(sorted);
    }

    if (lp_idmap_count(raw_map)>INT_MAX) { lp_idmap_free(raw_map); st->spectral_error=-2; return; }
    int nr=(int)lp_idmap_count(raw_map);
    if (nr<3) { lp_idmap_free(raw_map); return; }
    const lp_id *raw_nodes=lp_idmap_keys(raw_map);
    lp_strmap *pairs=lp_strmap_sized(sizeof(double));
    double hop_keep=lp_clamp01(1.0-fw->lambda);
    double lam=lp_clamp01(fw->lambda);

    for (int r = 0; r < nr; r++) {
        const Cell *x = cell_find(fd, &raw_nodes[r]);
        if (x) {
            int64_t iv = lp_idmap_find(raw_map, &x->via);
            if (iv >= 0 && iv < nr && (int)iv != r) {
                double edge_g = x->chain_conf > 0.0 ? x->chain_conf : (x->has_r && fw ? lp_confidence(&x->r, fw->k) : x->force);
                if (x->lateral_hop) edge_g = lp_cond_series(edge_g, lam);
                lp_spectral_edge(pairs,r,(int)iv,edge_g);
            } else if (!lp_id_eq(&x->via, &(lp_id){{0}})) {
                const Cell *vx = cell_find(fd, &x->via);
                if (vx) {
                    int64_t iv2 = lp_idmap_find(raw_map, &vx->via);
                    if (iv2 >= 0 && iv2 < nr && (int)iv2 != r) {
                        double g1 = vx->chain_conf > 0.0 ? vx->chain_conf : vx->force;
                        double g2 = x->chain_conf > 0.0 ? x->chain_conf : x->force;
                        double g = lp_cond_series(g1, g2);
                        if (x->lateral_hop || vx->lateral_hop) g = lp_cond_series(g, lam);
                        lp_spectral_edge(pairs,r,(int)iv2,g);
                    }
                }
            }
            for (int j = 0; j < st->nocc; j++) {
                if (!st->composed[j] || !bit_test(&st->open, j)) continue;
                int64_t ij = lp_idmap_find(raw_map, &st->occ[j]);
                if (ij < 0 || ij >= nr || (int)ij == r) continue;
                int has_dir = bit_test(&x->direct_support, j) != 0;
                int has_sup = bit_test(&x->support, j) != 0;
                if (has_dir || has_sup) {
                    double g = lp_cond_series(st->role[j], x->force);
                    if (!has_dir || x->lateral_hop) g = lp_cond_series(g, lam);
                    lp_spectral_edge(pairs,r,(int)ij,g);
                }
            }
        }
        for (int j = 0; j < st->nocc; j++) {
            if (!st->composed[j] || !bit_test(&st->open, j)) continue;
            int64_t ij = lp_idmap_find(raw_map, &st->occ[j]);
            if (ij < 0 || ij >= nr || (int)ij == r) continue;
            if (fw && fw->walks > 0 && fw->steps > 0) {
                int v = visits(st, &raw_nodes[r], j);
                if (v > 0) {
                    double gw = lp_cond_series(st->role[j], (double)v / (double)(fw->walks * fw->steps));
                    lp_spectral_edge(pairs,r,(int)ij,gw);
                }
            }
            if (st->ctx_n[j] > 0) {
                int b = beside(st, j, &raw_nodes[r]);
                if (b >= 2) {
                    double gb = lp_cond_series(st->role[j], (double)b / (double)st->ctx_n[j]);
                    lp_spectral_edge(pairs,r,(int)ij,gb);
                }
            }
        }
        int list; uint32_t slot;
        if (lp_reading_of(hw,&raw_nodes[r],&list,&slot)) {
            for (size_t b = 0; b < hw->nlists; b++) {
                if (b == (size_t)list) continue;
                int b_bank = 0;
                for (size_t bk = 0; bk < hw->nbanks; bk++) b_bank |= (hw->bank[bk].list == &hw->list[b]);
                if (b_bank) continue;
                const lp_edge *edges = NULL;
                size_t ne = lp_highway_edges(hw, hw->list[list].name, slot, hw->list[b].name, &edges);
                for (size_t e = 0; e < ne; e++) {
                    const lp_tier0_record *rec = lp_highway_at(hw, &hw->list[b], edges[e].to);
                    if (!rec) continue;
                    int64_t it = lp_idmap_find(raw_map, &rec->id);
                    if (it < 0 || it >= nr || (int)it == r) continue;
                    lp_spectral_edge(pairs,r,(int)it,hop_keep);
                }
            }
        }
    }

    lp_spectral_solve(st,raw_map,pairs);
}

double lp_spectral_commute_cond(const SpectralField *sf, const lp_id *a, const lp_id *b){
    if (!sf || !sf->ready || !a || !b) return 0.0;
    if (lp_id_eq(a, b)) return 1.0;
    int64_t ia = lp_idmap_find(sf->idx_of, a), ib = lp_idmap_find(sf->idx_of, b);
    if (ia < 0 || ib < 0 || ia >= sf->n || ib >= sf->n) return 0.0;
    /* The projection estimates resistance within a component. Connectivity
     * itself is exact, even when the projection omits null modes. */
    if (*lp_idmap_value(sf->idx_of,(size_t)ia) != *lp_idmap_value(sf->idx_of,(size_t)ib) || sf->fiedler_mode<0) return 0.0;
    double r_eff = 0.0; int used = 0;
    for (int m = sf->fiedler_mode; m < sf->k; m++) {
        double d = sf->Y[(size_t)ia * (size_t)sf->k + (size_t)m] - sf->Y[(size_t)ib * (size_t)sf->k + (size_t)m];
        double d2 = d * d;
        r_eff += d2 / sf->lambda[m];
        used++;
    }
    if (!used || !isfinite(r_eff)) return 0.0;
    return 1.0 / (1.0 + r_eff);
}

double lp_spectral_basin_align(const SpectralField *sf, const lp_id *id){
    if (!sf || !sf->ready || !id || sf->k < 1 || sf->fiedler_mode < 0 || sf->fiedler_mode >= sf->k) return 1.0;
    if (sf->basin_pos > 0.0 && sf->basin_neg > 0.0) return 1.0;
    if (!(sf->basin_pos > 0.0) && !(sf->basin_neg > 0.0)) return 1.0;
    int64_t ix = lp_idmap_find(sf->idx_of, id);
    if (ix < 0 || ix >= sf->n) return 1.0;
    double u0 = sf->Y[(size_t)ix * (size_t)sf->k + (size_t)sf->fiedler_mode];
    if (u0 * sf->dom_basin >= -1e-9) return 1.0;
    return lp_clamp01(sf->fiedler_gap);
}
