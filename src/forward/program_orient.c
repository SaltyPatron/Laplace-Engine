/* Forward pass witness-refusal scope, ORIENT joint reading resolution, and SCAN A* highway routing. */
#include "program_endpoints.h"
#include <omp.h>

static _Thread_local const Field *CAND_FD;

/* Enforce firmware `refuse witness` directives across all scoped substrate probes in one registry lookup. */
void lp_program_apply_refuse_witness_scope(State *st){
    const Firmware *fw = st ? st->fw : NULL;
    if (!st || !fw || fw->nrefuse_witness <= 0 || !st->pg || !st->rd) return;
    if (st->witness_scoped && st->nwitness_scope <= 0) return;

    Args wa = { 0 };
    PGresult *wq = call_st(st, LP_SQL_WITNESS_TRUST_ALL, &wa);
    args_free(&wa);
    if (!wq) return;

    int nw = PQntuples(wq);
    if (nw <= 0) {
        PQclear(wq);
        return;
    }
    RegisteredWitness *reg=reader_witness_records(st->rd,wq);
    PQclear(wq);

    lp_id *need_sub = malloc(sizeof(lp_id) * (size_t)nw);
    int nsub = 0;
    for (int i=0;i<nw;i++)
        if (reg[i].has_record) need_sub[nsub++]=reg[i].record;
    if (nsub > 0) reader_prefetch_direct(st->rd, need_sub, (size_t)nsub);
    free(need_sub);

    lp_id *kept = malloc(sizeof(lp_id) * (size_t)nw);
    int nkept = 0, nref = 0;
    for (int i = 0; i < nw; i++) {
        if (st->witness_scoped) {
            int in_caller_scope = 0;
            for (int s = 0; s < st->nwitness_scope && !in_caller_scope; s++)
                in_caller_scope = lp_id_eq(&reg[i].trunk, &st->witness_scope[s]);
            if (!in_caller_scope) continue;
        }
        int is_refused = 0;
        for (int z = 0; z < fw->nrefuse_witness && !is_refused; z++) {
            if (lp_id_eq(&reg[i].trunk, &fw->id.refuse_witness[z])) is_refused = 1;
            else if (reg[i].has_record && lp_id_eq(&reg[i].record, &fw->id.refuse_witness[z])) is_refused = 1;
        }
        if (!is_refused && reg[i].has_record) {
            lp_id sub[1];
            size_t snp = reader_parts(st->rd, &reg[i].record, sub, 1);
            if (snp > 0) {
                for (int z = 0; z < fw->nrefuse_witness && !is_refused; z++)
                    if (lp_id_eq(&sub[0], &fw->id.refuse_witness[z])) is_refused = 1;
            }
        }
        if (is_refused) nref++;
        else kept[nkept++] = reg[i].trunk;
    }
    lp_free(reg);

    if (nref > 0) {
        st->refused += (uint64_t)nref;
        free(st->owned_witness_scope);
        st->owned_witness_scope = kept;
        st->witness_scope = st->owned_witness_scope;
        st->nwitness_scope = nkept;
        st->witness_scoped = 1;
    } else {
        free(kept);
    }
}

/* Tighten A*'s admissible optimality ceiling whenever SCAN grounds the required
 * open obligations at a lower cumulative Glicko-2 / hop-tax path cost. */
static void scan_update_bound(const State *st, const lp_highway *hw, const Bits *req_mask, int need,
                              int multi_joint, double *anchor_best, double *best_bound,
                              const Cell *cx, double cost){
    if (!cx || need <= 0 || cx->lateral_hop || !cx->has_r || !isfinite(cost)) return;
    if (!lp_program_is_realizable_answer_cell(st, hw, cx)) return;
    if (multi_joint) {
        if (!(cx->evidence_conf > 0.0)) return;
        Bits jsup = cx->direct_support;
        bit_intersect(st->pool, &jsup, &cx->evidence_support);
        if (bit_count_and(&jsup, req_mask) >= need && cost < *best_bound)
            *best_bound = cost;
        return;
    }
    int updated = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (!bit_test(req_mask, i) || !bit_test(&cx->direct_support, i)) continue;
        if (cost < anchor_best[i]) { anchor_best[i] = cost; updated = 1; }
    }
    if (!updated) return;
    double worst = 0.0;
    for (int i = 0; i < st->nocc; i++) {
        if (!bit_test(req_mask, i)) continue;
        if (!isfinite(anchor_best[i])) return;
        if (anchor_best[i] > worst) worst = anchor_best[i];
    }
    if (worst < *best_bound) *best_bound = worst;
}

/* Best-first A* from centres across rated strands & highway crosswalks with admissible
 * 4D angle4 + spectral heuristic and shortest-path lowest-cost optimality pruning. */
void lp_program_scan(State *st, Field *fd, const lp_id *centre, int nc, const Bits *req_ops, int coordinated){
    const Firmware *fw = st->fw; const lp_highway *hw = lp_highway_map(NULL);
    if (nc <= 0 || envelope_hit(st)) return;
    lp_frontier *fr = lp_frontier_new();
    Bits req_mask = req_ops ? *req_ops : st->open;
    int need = bit_count_and(&req_mask, &req_mask);
    if (need <= 0) {
        req_mask = st->open;
        need = bit_count_and(&req_mask, &req_mask);
    }
    int multi_joint = (!coordinated && need >= 2);
    double *anchor_best = (!multi_joint && need > 0 && st->nocc > 0) ? lp_alloc((size_t)st->nocc * sizeof *anchor_best) : NULL;
    if (anchor_best) for (int i = 0; i < st->nocc; i++) anchor_best[i] = INFINITY;
    double best_bound = INFINITY;

    double goal_c[4] = { 0 };
    int has_goal = 0, goal_checked = 0;
    uint64_t anchor_masks[64];
    uint64_t anchor_lf = 0, anchor_wf = 0;
    int n_anchor_masks = 0;
    const lp_bank *lexfile_bk = hw ? lp_highway_bank(hw, "lexfile") : NULL;
    const lp_bank *wnframe_bk = hw ? lp_highway_bank(hw, "wnframe") : NULL;
    for (int i = 0; i < st->nocc && n_anchor_masks < 64; i++) {
        if (st->composed[i] && bit_test(&req_mask, i) && st->has_occ_mask[i]) {
            uint64_t am = st->occ_mask[i] & ~UINT64_C(0xFF);
            if (am) anchor_masks[n_anchor_masks++] = am;
        }
    }
    for (int i = 0; i < nc && n_anchor_masks < 64; i++) {
        const Cell *cc = cell_find(fd, &centre[i]);
        if (cc) {
            anchor_lf |= cc->lexfile_bits;
            anchor_wf |= cc->wnframe_bits;
            if (cc->has_mask) {
                uint64_t cm = cc->mask & ~UINT64_C(0xFF);
                if (cm) anchor_masks[n_anchor_masks++] = cm;
                if (lexfile_bk) { int lfs = lp_mask_get(cc->mask, lexfile_bk); if (lfs >= 0 && lfs < 64) anchor_lf |= (UINT64_C(1) << lfs); }
                if (wnframe_bk) { int wfs = lp_mask_get(cc->mask, wnframe_bk); if (wfs >= 0 && wfs < 64) anchor_wf |= (UINT64_C(1) << wfs); }
            }
        }
    }

    for (int i = 0; i < nc; i++) {
        const Cell *cc = cell_find(fd, &centre[i]);
        uint32_t base_h = cc ? (uint32_t)(cc->layer + 1) : 0u;
        double base_c = (fw->order_witness && cc && cc->best_pos > 1)
            ? fw->witness_decay * log((double)cc->best_pos) : 0.0;
        lp_frontier_reach(fr, &centre[i], NULL, NULL, base_c, 0.0, base_h);
    }
    int rounds = 0; const lp_reached *x;
    lp_vec(lp_reached) wave={0};
    lp_vec(int) sources={0};
    Ids operands={0};
    /* Per-hop selectivity cache and open-anchor goal set so intermediate
     * ontology/surface mega-hubs (df > fw->fan) never spray 4,096 random
     * unconditioned claims per wave; they only probe conditioned goal edges
     * back into open anchors/centres in O(log N + K). */
    lp_idmap *df_cache = lp_idmap_sized(sizeof(int64_t));
    if (st->df_ready && st->df_exact) {
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i]) continue;
            bool fresh = false;
            int64_t *slot = lp_idmap_get(df_cache, &st->occ[i], &fresh);
            if (fresh) *slot = st->df_exact[i];
        }
    }
    lp_idmap *goal_set = lp_idmap_new();
    for (int i = 0; i < st->nocc; i++) {
        if (st->composed[i] && bit_test(&req_mask, i))
            lp_idmap_put(goal_set, &st->occ[i], NULL);
    }
    for (int i = 0; i < nc; i++) lp_idmap_put(goal_set, &centre[i], NULL);
    const lp_id *open_goals = lp_idmap_keys(goal_set);
    int n_open_goals = (int)lp_idmap_count(goal_set);
    /* A* optimality termination: every edge costs at least fw->lambda and
     * 0 <= h_est <= fw->lambda, so once lp_frontier_least(fr) > best_bound
     * no unexplored path can beat or tie the best grounded solution.
     * When no grounded solution has been found yet (!isfinite(best_bound)),
     * cap unreachable expansion at fw->hops lowest-cost waves so dead-end
     * queries never crawl unbounded components. */
    int stall_rounds = 0;
    int best_cov_seen = 0;
    for (int z = 0; z < fd->n; z++) {
        if (!fd->c[z].lateral_hop) {
            int cv = bit_count_and(&fd->c[z].support, &req_mask);
            if (cv > best_cov_seen) best_cov_seen = cv;
        }
    }
    size_t pop_cap = fw->breadth > 0 ? (size_t)fw->breadth : SIZE_MAX;
    while (!envelope_hit(st)) {
        double least_f = lp_frontier_least(fr);
        if (!isfinite(least_f) || least_f > best_bound) break;
        if (!isfinite(best_bound) && (rounds >= fw->hops || rounds >= 3 || stall_rounds >= 1)) break;
        rounds++;
        wave.n=0;
        size_t wave_cap = (!isfinite(best_bound) && pop_cap > 16u) ? 16u : pop_cap;
        while (wave.n < wave_cap && lp_frontier_least(fr) <= best_bound && (x=lp_frontier_next(fr)))
            lp_push(&wave,*x);
        if (!wave.n) break;
        int n=(int)wave.n,m=0;
        const lp_reached *batch=wave.v;
        lp_vec_reserve(&operands,wave.n); lp_vec_reserve(&sources,wave.n);
        lp_id *ids=operands.v;
        int *who=sources.v;
        /* Centres can already carry the depth of earlier layers. */
        uint32_t depth=0;
        for (int i = 0; i < n; i++) {
            /* Every outgoing edge adds at least fw->lambda; prune nodes whose
             * minimum possible child cost already exceeds best_bound. */
            if (batch[i].cost + fw->lambda > best_bound) continue;
            if (rounds > 1) {
                const Cell *bc = cell_find(fd, &batch[i].id);
                if (bc && (bc->lateral_hop || bc->onward == ROUTE_PROPERTY)) continue;
            }
            /* This counts unexpanded frontier visits, not missing results.
             * The terminal itself remains eligible at the declared depth. */
            uint32_t max_d = (uint32_t)fw->hops;
            if (st->envelope && st->envelope->max_hops > 0 && st->envelope->max_hops < max_d)
                max_d = st->envelope->max_hops;
            if (batch[i].hops >= max_d) {
                st->scan_depth_stops++;
                continue;
            }
            if (batch[i].hops>depth) depth=batch[i].hops;
            ids[m] = batch[i].id; who[m++] = i;
        }
        if (!m) continue;
        if (!require_depth(st,depth+1)) break;
        if (st->work.hops<depth+1) st->work.hops=depth+1;

        if (hw) {
            for (int e = 0; e < m; e++) {
                const lp_reached *at = &batch[who[e]]; int list; uint32_t slot;
                if (!lp_reading_of(hw, &at->id, &list, &slot)) continue;
                /* Expand semantic highway strata in strict authority order
                 * (INTERLINGUAL ili/language -> FRAME -> SYNSET) and never
                 * traverse crosswalk-only legacy tagsets or sentence templates. */
                static const int32_t STRATA_ORDER[3] = {
                    LP_STRATUM_INTERLINGUAL, LP_STRATUM_FRAME, LP_STRATUM_SYNSET
                };
                for (int si = 0; si < 3; si++) {
                    int32_t want_stratum = STRATA_ORDER[si];
                    double stratum_tax = fw->lambda * (1.0 + 0.10 * (double)si);
                    for (size_t b = 0; b < hw->nlists; b++) {
                        if ((int)b == list) continue;
                        if (lp_highway_list_stratum(hw->list[b].name) != want_stratum) continue;
                        const lp_edge *edges; size_t ne = lp_highway_edges(hw, hw->list[list].name, slot, hw->list[b].name, &edges);
                        for (size_t k = 0; k < ne; k++) {
                            const lp_tier0_record *rec = lp_highway_at(hw, &hw->list[b], edges[k].to);
                            if (!rec) continue;
                            double cost = at->cost + stratum_tax;
                            if (cost > best_bound) continue;
                            if (!goal_checked && st->nocc > 0) {
                                goal_checked = 1;
                                double *pc = lp_alloc((size_t)st->nocc * 4 * sizeof *pc);
                                uint8_t *hc = lp_alloc((size_t)st->nocc);
                                if (program_coords(st, st->occ, st->nocc, pc, hc)) {
                                    double wsum = 0.0;
                                    for (int qi = 0; qi < st->nocc; qi++) {
                                        if (!hc[qi] || !st->composed[qi]) continue;
                                        double qw = st->salience[qi] > 0.0 ? st->salience[qi] : st->role[qi];
                                        if (qw > 0.0) { for (int d = 0; d < 4; d++) goal_c[d] += qw * pc[4 * qi + d]; wsum += qw; }
                                    }
                                    if (wsum > 0.0) { for (int d = 0; d < 4; d++) goal_c[d] /= wsum; has_goal = 1; }
                                }
                                lp_free(pc); lp_free(hc);
                            }
                            double ang_keep = 1.0;
                            if (has_goal) {
                                lp_coord coord; double pt[4];
                                memcpy(coord.m, rec->m, sizeof coord.m);
                                lp_coord_xyzm(&coord, pt);
                                double ang = lp_angle4(pt, goal_c);
                                if (isfinite(ang) && ang > 0.0) {
                                    if (ang > 3.14159265358979323846) ang = 3.14159265358979323846;
                                    ang_keep = lp_clamp01(1.0 - (ang / 3.14159265358979323846));
                                }
                            }
                            double c_ct = lp_spectral_commute_cond(&st->spectral, &at->id, &rec->id);
                            double prox = lp_cond_parallel(ang_keep, c_ct);
                            double h_est = fw->lambda * lp_clamp01(1.0 - prox);
                            int can_expand = (at->hops + 1 < (uint32_t)fw->hops) && (cost + fw->lambda <= best_bound);
                            if (can_expand && !lp_frontier_reach(fr, &rec->id, &at->id, &at->id, cost, h_est, at->hops + 1)) continue;
                            const Cell *ca = cell_find(fd, &at->id);
                            Bits sup = ca ? ca->support : (Bits){ 0 };
                            Bits dsup = ca ? ca->direct_support : (Bits){ 0 };
                            double ca_force = ca ? ca->force : lp_clamp01(1.0 - stratum_tax);
                            int had_r = ca ? ca->has_r : 0; lp_rating cr = ca ? ca->r : lp_rating_stock();
                            lp_id ca_cid = ca ? ca->claim_id : (lp_id){{0}};
                            Cell *cx = cell(fd, &rec->id); cx->routes[R_SCAN]++;
                            double cw_g = lp_cond_series(ca_force, lp_clamp01(1.0 - stratum_tax));
                            cx->force = lp_cond_parallel(cx->force, cw_g);
                            bit_union(st->pool, &cx->support, &sup);
                            bit_union(st->pool, &cx->direct_support, &dsup);
                            if (cost < cx->cost) { cx->cost = cost; if (had_r) { cx->r = cr; cx->has_r = 1; cx->via = at->id; cx->rel = at->id; cx->claim_id = ca_cid; } }
                            scan_update_bound(st, hw, &req_mask, need, multi_joint, anchor_best, &best_bound, cx, cost);
                        }
                    }
                }
            }
        }

        if (envelope_hit(st)) break;
        const lp_list *lang_list = hw ? lp_highway_list(hw, "language") : NULL;
        if (rounds > 1 && m > 0 && lang_list) {
            int km = 0;
            for (int e = 0; e < m; e++) {
                int skip_e = (lang_list && lp_highway_slot(hw, lang_list, &ids[e]) >= 0);
                if (skip_e) continue;
                ids[km] = ids[e]; who[km] = who[e]; km++;
            }
            m = km;
            if (!m) continue;
        }
        double scan_start=now();
        EndpointRows rows={0};
        if (fw->fan > 0 && !st->witness_scoped && st->pg && m > 0) {
            Ids uncached = {0};
            for (int e = 0; e < m; e++) {
                const Cell *ec = cell_find(fd, &ids[e]);
                if (ec && ec->has_df) {
                    bool fresh = false;
                    int64_t *slot = lp_idmap_get(df_cache, &ids[e], &fresh);
                    if (fresh) *slot = ec->cached_df;
                } else if (!lp_idmap_lookup(df_cache, &ids[e])) {
                    lp_push(&uncached, ids[e]);
                }
            }
            if (uncached.n > 0 && require_probes(st, 1)) {
                lp_mask *um = lp_zalloc(uncached.n * sizeof *um);
                LpPostingStats *pst = lp_alloc(uncached.n * sizeof *pst);
                posting_stats_of(st->pg, uncached.v, (int)uncached.n, um, NULL, pst);
                st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)uncached.n;
                for (size_t u = 0; u < uncached.n; u++) {
                    bool fresh = false;
                    int64_t *slot = lp_idmap_get(df_cache, &uncached.v[u], &fresh);
                    *slot = pst[u].df;
                    Cell *uc = cell_find(fd, &uncached.v[u]);
                    if (uc) {
                        uc->mask = um[u]; uc->has_mask = 1;
                        uc->cached_df = pst[u].df; uc->has_df = 1;
                    }
                    if (rounds == 1 && n_anchor_masks < 64 && (um[u] & ~UINT64_C(0xFF)))
                        anchor_masks[n_anchor_masks++] = um[u] & ~UINT64_C(0xFF);
                }
                lp_free(pst); lp_free(um);
            }
            lp_vec_free(&uncached);

            lp_id *sel_ids = lp_alloc((size_t)m * sizeof *sel_ids);
            int *sel_map = lp_alloc((size_t)m * sizeof *sel_map);
            lp_id *hub_ids = lp_alloc((size_t)m * sizeof *hub_ids);
            int *hub_map = lp_alloc((size_t)m * sizeof *hub_map);
            int nsel = 0, nhub = 0;
            for (int e = 0; e < m; e++) {
                const int64_t *dfp = lp_idmap_lookup(df_cache, &ids[e]);
                if (dfp && *dfp > (int64_t)fw->fan) {
                    hub_ids[nhub] = ids[e]; hub_map[nhub++] = e;
                } else {
                    sel_ids[nsel] = ids[e]; sel_map[nsel++] = e;
                }
            }
            EndpointRows sel_r = nsel > 0 ? read_endpoints(st, sel_ids, nsel, false) : (EndpointRows){0};
            for (int r = 0; r < sel_r.n; r++) sel_r.rows[r].src = sel_map[sel_r.rows[r].src];
            EndpointRows hub_r = (nhub > 0 && n_open_goals > 0 && !envelope_hit(st))
                ? read_opposite_endpoints(st, hub_ids, nhub, open_goals, n_open_goals)
                : (EndpointRows){0};
            for (int r = 0; r < hub_r.n; r++) hub_r.rows[r].src = hub_map[hub_r.rows[r].src];
            if (sel_r.n > 0 && hub_r.n > 0) {
                rows.owner = sel_r.owner; rows.owner2 = hub_r.owner;
                rows.n = sel_r.n + hub_r.n;
                rows.rows = lp_alloc((size_t)rows.n * sizeof *rows.rows);
                memcpy(rows.rows, sel_r.rows, (size_t)sel_r.n * sizeof *rows.rows);
                memcpy(rows.rows + sel_r.n, hub_r.rows, (size_t)hub_r.n * sizeof *rows.rows);
                lp_free(sel_r.rows); lp_free(hub_r.rows);
            } else if (sel_r.n > 0) {
                rows = sel_r; release_endpoint_rows(&hub_r);
            } else {
                rows = hub_r; release_endpoint_rows(&sel_r);
            }
            if (lp_program_cli_times && st->trace_out && nhub > 0)
                fprintf(st->trace_out, "[TIME] scan[%d] hub_filter sel=%d hubs=%d->goal_rows=%d\n",
                        rounds, nsel, nhub, hub_r.n);
            lp_free(sel_ids); lp_free(sel_map); lp_free(hub_ids); lp_free(hub_map);
        } else {
            rows=read_endpoints(st,ids,m,false);
        }
        int nh=rows.n;
        Hold *hh=rows.rows;

        if (lp_program_cli_times && st->trace_out)
            fprintf(st->trace_out,"[TIME] scan[%d] endpoints(%d)=%.1fms nh=%d\n",rounds,m,(now()-scan_start)*1000.0,nh);
        lp_index_internal_heads(st, hh, nh);
        /* Freeze this entire wave before visiting its packed paths. No reader,
         * ICU state or frontier mutations are shared by worker lanes. Keep
         * the source row ordinal for a stable reduction across thread counts. */
        /* A field cell may move as the reduction inserts targets. Copy the
         * support once per source, before any updates in this wave. */
        typedef struct {
            Bits sup, nsup, dsup, lex_sup;
            double lex_conf;
            lp_id origin_claim, origin_sense;
            int bridge, lateral_hop;
        } ScanSource;
        typedef struct {
            lp_id target, entity, rel; lp_rating r; double g, edge_conf; Bits covered, pred_sup, pred_nsup;
            int source, coord, flip, is_bridge, lat, linked, has_pred, saturated_spray, property, gloss_val; uint32_t hops;
        } ScanPush;
        ScanPush *pushes = lp_zalloc((size_t)(nh ? nh : 1)*sizeof *pushes);
        ScanSource *parents = lp_zalloc((size_t)m * sizeof *parents);
        for (int e=0; e<m; e++) {
            const Cell *ca=cell_find(fd,ids+e);
            if (ca) parents[e]=(ScanSource){ca->support, ca->neg_support, ca->direct_support,
                                            ca->lexical_support, ca->lexical_conf,
                                            ca->origin_claim, ca->origin_sense,
                                            ca->bridge, ca->lateral_hop};
        }
        int lanes = omp_get_max_threads();
        if (lanes > nh) lanes = nh ? nh : 1;
        if (st->nocc > 128) lanes = 1; /* Bits uses inline w[2] for <=128 occurrences; >128 allocates in OccPool */
        int workers=0;
        double project_start=now();
        EndpointBatch endpoints=project_endpoints(st,ids,m,hh,nh,NULL,fw->breadth,"scan");
        #pragma omp parallel num_threads(lanes) reduction(+:workers)
        {
        int active = 0;
        #pragma omp for schedule(static)
        for (int r = 0; r < nh; r++) {
            active = 1;
            if (!endpoints.rows[r].n) continue;
            int e = hh[r].src;
            const lp_reached *at = &batch[who[e]];
            const Endpoint rn=endpoints.rows[r];
            lp_path path=endpoint_path(hh+r);
            int other=endpoints.rows[r].other;
            if (rn.n == 2 && (lp_id_eq(&at->id, &st->handle) || lp_id_eq(&at->id, &st->prompt))) continue;
            if (lp_id_eq(&rn.to, &st->prompt) || lp_id_eq(&rn.to, &st->handle) || (hw && lp_highway_bank_of(hw, &rn.to, NULL))) continue;
            if (lp_prompt_first(st,&rn.to)>=0) continue;
            lp_rating rt = hh[r].r;
            double sw=endpoints.rows[r].weight; if (sw <= 0.0) continue;
            const ScanSource *ca = parents+e;
            lp_id rel = rn.n >= 3 ? rn.relation : at->id;
            int flip = fw->nnegate_relation && lp_path_middle_any(path,fw->id.negate_relation,fw->nnegate_relation);
            int is_bridge = (rn.n >= 3 && is_lexical_sense_rel(st, &rel))
                ? ((other == rn.n - 1) ? 1 : (other == 0 ? -1 : 0))
                : 0;
            int fwd_bridge = (rn.n == 2 && ca->bridge && other == 1);
            int lat = ca->lateral_hop || (rn.n == 2 && !fwd_bridge) || is_lateral_hop_rel(st, &rel) || (is_bridge < 0);
            int gloss_val = (rn.n >= 3 && other == rn.n - 1 && is_gloss_rel(st, &rel));
            Bits pred_sup = {0}, pred_nsup = {0}, covered = {0};
            int has_pred = (!lat && !internal_head(st, &rel))
                ? lp_match_predicate_runs(st, tuple_packed(path), &pred_sup, &pred_nsup, NULL)
                : 0;
            int linked = (!lat && !flip && !internal_head(st, &rel) && endpoints.rows[r].confidence > 0.0)
                ? tuple_support_runs(st, &rn.to, &at->id, tuple_packed(path), &covered)
                : 0;
            /* Non-negative MAP / information-theoretic A* edge cost:
             *   epistemic standing (lp_cost >= lambda)
             * + firmware weight (-ln sw >= 0)
             * + operator branching specificity (ln rel_deg >= 0; discounted when prompt requests rel)
             * + context-alignment drift (0 on prompt intersection/convergence, +lambda otherwise)
             * + highway bank compatibility (0 on match or orthogonal bank, +lambda on same-bank mismatch). */
            double rdeg_nats = rn.rel_deg > 1u ? log((double)rn.rel_deg) : 0.0;
            double spec_cost = has_pred ? (fw->lambda * rdeg_nats) : rdeg_nats;
            int meets_other = 0;
            const Cell *existing = cell_find(fd, &rn.to);
            if (existing) {
                for (int w = 0; w < position_words(st) && !meets_other; w++) {
                    uint64_t diff = (bit_word(&existing->support, w) & bit_word(&st->open, w)) & ~bit_word(&ca->sup, w);
                    if (diff) meets_other = 1;
                }
            }
            double ctx_cost = (has_pred || linked || meets_other) ? 0.0 : fw->lambda;
            double bank_cost = 0.0;
            if (n_anchor_masks > 0 && hw) {
                int32_t slot = -1;
                const lp_bank *bk = lp_highway_bank_of(hw, &rel, &slot);
                if (bk && slot >= 0 && lp_bank_word(bk) == 0u) {
                    uint64_t bfield = lp_mask_field(bk) & ~UINT64_C(0xFF);
                    int any_has_bank = 0, any_matches = 0;
                    for (int ai = 0; ai < n_anchor_masks && !any_matches; ai++) {
                        if (anchor_masks[ai] & bfield) {
                            any_has_bank = 1;
                            if (lp_mask_has(anchor_masks[ai], bk, (uint32_t)slot)) any_matches = 1;
                        }
                    }
                    if (any_has_bank && !any_matches) bank_cost = fw->lambda;
                }
                if (bank_cost == 0.0 && existing && !meets_other && !has_pred && !linked) {
                    uint64_t tlf = existing->lexfile_bits;
                    uint64_t twf = existing->wnframe_bits;
                    if (existing->has_mask) {
                        if (lexfile_bk) { int lfs = lp_mask_get(existing->mask, lexfile_bk); if (lfs >= 0 && lfs < 64) tlf |= (UINT64_C(1) << lfs); }
                        if (wnframe_bk) { int wfs = lp_mask_get(existing->mask, wnframe_bk); if (wfs >= 0 && wfs < 64) twf |= (UINT64_C(1) << wfs); }
                    }
                    if (anchor_lf && tlf && !(anchor_lf & tlf)) bank_cost += fw->lambda * 0.5;
                    if (anchor_wf && twf && !(anchor_wf & twf)) bank_cost += fw->lambda * 0.5;
                }
            }
            double cost = at->cost + lp_cost(&rt, fw->k, fw->lambda) - log(sw) + spec_cost + ctx_cost + bank_cost;
            int saturated_spray = (fw->fan > 0 && rn.src_deg >= (uint32_t)fw->fan && !has_pred && !linked && !meets_other);
            ScanPush *sp = &pushes[r];
            *sp = (ScanPush){
                .target=rn.to, .source=e, .entity=hh[r].entity, .rel=rel, .r=rt, .g=cost,
                .edge_conf=endpoints.rows[r].confidence, .covered=covered,
                .pred_sup=pred_sup, .pred_nsup=pred_nsup,
                .property=rn.property, .gloss_val=gloss_val, .linked=linked,
                .has_pred=has_pred, .saturated_spray=saturated_spray,
                .flip=flip, .is_bridge=is_bridge, .lat=lat, .hops=at->hops+1
            };
        }
        workers+=active;
        }
        st->refused+=endpoints.refused;
        release_endpoints(&endpoints);
        release_endpoint_rows(&rows);
        int npush=0, nneed_h=0;
        for (int r=0; r<nh; r++) if (pushes[r].hops) {
            const ScanPush *sp = &pushes[r];
            if (!sp->lat && !sp->property && !sp->gloss_val && !sp->saturated_spray &&
                (int)sp->hops < fw->hops && sp->g + fw->lambda <= best_bound)
                nneed_h++;
            if (npush!=r) pushes[npush]=pushes[r];
            npush++;
        }
        if (lp_program_cli_times && st->trace_out)
            fprintf(st->trace_out,"[TIME] scan[%d] project=%.1fms inputs=%d paths=%d routes=%d workers=%d\n",
                    rounds,(now()-project_start)*1000.0,m,nh,npush,workers);
        if (nneed_h > 0 && !goal_checked && st->nocc > 0) {
            goal_checked = 1;
            double *pc = lp_alloc((size_t)st->nocc * 4 * sizeof *pc);
            uint8_t *hc = lp_alloc((size_t)st->nocc);
            if (program_coords(st, st->occ, st->nocc, pc, hc)) {
                double wsum = 0.0;
                for (int qi = 0; qi < st->nocc; qi++) {
                    if (!hc[qi] || !st->composed[qi]) continue;
                    double qw = st->salience[qi] > 0.0 ? st->salience[qi] : st->role[qi];
                    if (qw > 0.0) { for (int d = 0; d < 4; d++) goal_c[d] += qw * pc[4 * qi + d]; wsum += qw; }
                }
                if (wsum > 0.0) { for (int d = 0; d < 4; d++) goal_c[d] /= wsum; has_goal = 1; }
            }
            lp_free(pc); lp_free(hc);
        }
        double *pts = NULL, *angles = NULL;
        uint8_t *has = NULL;
        if (has_goal && nneed_h > 0) {
            lp_idmap *hm = lp_idmap_new();
            for (int i = 0; i < npush; i++) {
                ScanPush *sp=pushes+i;
                sp->coord=-1;
                if (sp->lat || sp->property || sp->gloss_val || sp->saturated_spray ||
                    (int)sp->hops >= fw->hops || sp->g + fw->lambda > best_bound) continue;
                /* The angle only orders an improved frontier entry. The
                 * incumbent cost/hops pair can only improve during reduction.
                 * Keep even dominated routes for the evidence folds below. */
                const lp_reached *known=lp_frontier_find(fr,&sp->target);
                if (known && (sp->g>known->cost ||
                    (sp->g==known->cost && sp->hops>=known->hops))) continue;
                sp->coord=(int)lp_idmap_put(hm,&sp->target,NULL);
            }
            size_t nu = lp_idmap_count(hm);
            if (nu) {
                pts=lp_alloc(sizeof(double)*4*nu);
                has=lp_zalloc(nu);
                if (program_coords(st,lp_idmap_keys(hm),(int)nu,pts,has)) {
                    angles=lp_alloc(sizeof(double)*nu);
                    lp_angle4_batch(goal_c, pts, nu, angles);
                }
            }
            if (lp_program_cli_times && st->trace_out)
                fprintf(st->trace_out,"[TIME] scan[%d] nonterminal=%d coordinate_keys=%zu\n",rounds,nneed_h,nu);
            lp_idmap_free(hm);
        }
        for (int i = 0; i < npush; i++) {
            const ScanPush *sp = &pushes[i];
            const ScanSource *source=parents+sp->source;
            const lp_id *from=ids+sp->source;
            const lp_reached *parent = lp_frontier_find(fr, from);
            if (parent && !parent->closed) continue; /* superseded within this batch */
            int can_expand = !sp->lat && !sp->property && !sp->gloss_val && !sp->saturated_spray &&
                             (int)sp->hops < fw->hops && sp->g + fw->lambda <= best_bound;
            int improved = !can_expand;
            if (can_expand) {
                double ang_keep = 1.0;
                if (angles && has && sp->coord>=0 && has[sp->coord]) {
                    double ang = angles[sp->coord];
                    if (isfinite(ang) && ang > 0.0) {
                        if (ang > 3.14159265358979323846) ang = 3.14159265358979323846;
                        ang_keep = lp_clamp01(1.0 - (ang / 3.14159265358979323846));
                    }
                }
                double c_ct = lp_spectral_commute_cond(&st->spectral, from, &sp->target);
                double h_est = fw->lambda * lp_clamp01(1.0 - lp_cond_parallel(ang_keep, c_ct));
                improved = lp_frontier_reach(fr, &sp->target, from, &sp->entity, sp->g, h_est, sp->hops);
            }
            int before_cx = fd->n;
            Cell *cx = cell(fd, &sp->target); cx->routes[R_SCAN]++;
            double scan_g = lp_cond_series(exp(-sp->g), lp_spectral_basin_align(&st->spectral, &sp->target));
            cx->force = lp_cond_parallel(cx->force, scan_g);
            lp_note_onward(cx,sp->lat,sp->property);
            int is_new_cx = (fd->n > before_cx);
            int first_claim_cx = (!cx->has_r && !cx->routes[R_CLAIM] && !cx->routes[R_LAYER] && cx->routes[R_SCAN] == 1);
            if (is_new_cx) { cx->lateral_hop = sp->lat; cx->layer = (int)sp->hops; }
            else {
                if (first_claim_cx && sp->lat) cx->lateral_hop = 1;
                else if (!sp->lat) cx->lateral_hop = 0;
                if ((!sp->lat || cx->lateral_hop) && (int)sp->hops < cx->layer) cx->layer = (int)sp->hops;
            }
            if (sp->flip) {
                bit_union(st->pool, &cx->support, &source->nsup);
                bit_union(st->pool, &cx->neg_support, &source->sup);
            } else {
                if (is_new_cx || !sp->lat || cx->lateral_hop) bit_union(st->pool, &cx->support, &source->sup);
                bit_union(st->pool, &cx->neg_support, &source->nsup);
            }
            if (!sp->lat && !sp->flip) {
                if (sp->hops <= 1) {
                    bit_union(st->pool, &cx->direct_support, &source->dsup);
                } else {
                    int new_da = bit_count_and(&source->dsup, &source->dsup);
                    int cur_da = bit_count_and(&cx->direct_support, &cx->direct_support);
                    if (new_da > cur_da || cur_da == 0) cx->direct_support = source->dsup;
                }
            }
            if (!sp->lat) cell_note_head(cx,&sp->rel);
            if (sp->has_pred) {
                if (sp->flip) {
                    bit_union(st->pool, &cx->support, &sp->pred_nsup);
                    bit_union(st->pool, &cx->direct_support, &sp->pred_nsup);
                    bit_union(st->pool, &cx->neg_support, &sp->pred_sup);
                } else {
                    bit_union(st->pool, &cx->support, &sp->pred_sup);
                    bit_union(st->pool, &cx->direct_support, &sp->pred_sup);
                    bit_union(st->pool, &cx->neg_support, &sp->pred_nsup);
                }
            }
            if (sp->linked || (sp->has_pred && !sp->lat && !sp->flip && sp->edge_conf > 0.0)) {
                Bits ev_cov = sp->covered;
                if (sp->has_pred) bit_union(st->pool, &ev_cov, &sp->pred_sup);
                bit_union(st->pool, &cx->support, &ev_cov);
                bit_union(st->pool, &cx->direct_support, &ev_cov);
                retain_tuple_support(st,cx,sp->entity,sp->has_pred,lp_confidence(&sp->r,fw->k),ev_cov);
            } else if (!sp->lat && !sp->flip && sp->gloss_val && source->lex_conf > 0.0 &&
                       !internal_head(st, &sp->rel) && sp->r.rating > LP_GLICKO_RATING &&
                       bit_count_and(&source->lex_sup, &st->open) > 0) {
                double proj_c = lp_cond_series(source->lex_conf, sp->edge_conf);
                if (retain_tuple_support(st, cx, sp->entity, 0, proj_c, source->lex_sup)) {
                    cx->lexical_source = source->origin_claim;
                    cx->lexical_from = source->origin_sense;
                    cx->lexical_concept = *from;
                    bit_union(st->pool, &cx->support, &source->lex_sup);
                    bit_union(st->pool, &cx->direct_support, &source->lex_sup);
                }
            }
            if (improved && sp->g < cx->cost) {
                cx->bridge = sp->is_bridge > 0;
                cx->cost = sp->g;
                cx->r = sp->r; cx->has_r = 1; cx->via = *from; cx->rel = sp->rel; cx->claim_id = sp->entity;
            }
            scan_update_bound(st, hw, &req_mask, need, multi_joint, anchor_best, &best_bound, cx, sp->g);
        }
        int wave_best_cov = best_cov_seen;
        for (int z = 0; z < fd->n; z++) {
            if (!fd->c[z].lateral_hop) {
                int cv = bit_count_and(&fd->c[z].support, &req_mask);
                if (cv > wave_best_cov) wave_best_cov = cv;
            }
        }
        if (wave_best_cov > best_cov_seen || isfinite(best_bound)) {
            best_cov_seen = wave_best_cov;
            stall_rounds = 0;
        } else {
            stall_rounds++;
        }
        lp_free(angles); lp_free(pts); lp_free(has); lp_free(parents); lp_free(pushes);
    }
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out,"[TIME] scan done waves=%d frontier=%zu best_bound=%.4g least_f=%.4g\n",
                rounds, lp_frontier_count(fr), best_bound, lp_frontier_least(fr));
    lp_idmap_free(goal_set);
    lp_idmap_free(df_cache);
    lp_free(anchor_best);
    lp_vec_free(&operands); lp_vec_free(&sources); lp_vec_free(&wave);
    lp_frontier_free(fr);
}

static int mapped(const lp_highway *h, const Cand *a, const Cand *b){
    const lp_edge *e; size_t n = lp_highway_edges(h, h->list[a->list].name, a->slot, h->list[b->list].name, &e);
    for (size_t k = 0; k < n; k++) if (e[k].to == b->slot) return 1;
    return 0;
}
static int holds_with(const lp_highway *h, const Cand *a, const Cand *b){
    return (a->list == b->list && a->slot == b->slot) || mapped(h, a, b) || mapped(h, b, a);
}
static double reading_compat(const State *st, const Field *fd, const Readings *R, const Cand *a, const Cand *b){
    if (holds_with(R->h, a, b)) return 1.0;
    const Cell *ca = &fd->c[a->cell], *cb = &fd->c[b->cell];
    double lam = st->fw ? lp_clamp01(st->fw->lambda) : 0.05;
    double hop_keep = lp_clamp01(1.0 - lam);
    double g = 0.0;
    if (((bit_word(&ca->support, b->occ >> 6) >> (b->occ & 63)) & 1) || ((bit_word(&cb->support, a->occ >> 6) >> (a->occ & 63)) & 1)) {
        g = lp_cond_parallel(g, hop_keep);
    }
    int v_ab = visits(st, &cb->id, a->occ) + visits(st, &ca->id, b->occ);
    if (v_ab >= 2) {
        double w_base = (st->fw && st->fw->walks > 0) ? (double)st->fw->walks : 1.0;
        g = lp_cond_parallel(g, (double)v_ab / ((double)v_ab + w_base));
    }
    int c_ab = beside_grounds(st, a->occ, &cb->id) + beside_grounds(st, b->occ, &ca->id);
    if (c_ab > 0) {
        g = lp_cond_parallel(g, lp_cond_series(hop_keep, (double)c_ab / 2.0));
    }
    int shared_other = 0;
    for (int w = 0; w < position_words(st) && !shared_other; w++) {
        uint64_t m = bit_word(&ca->support, w) & bit_word(&cb->support, w);
        if (w == (a->occ >> 6)) m &= ~(1ull << (a->occ & 63));
        if (w == (b->occ >> 6)) m &= ~(1ull << (b->occ & 63));
        if (m) shared_other = 1;
    }
    if (shared_other) g = lp_cond_parallel(g, lam);
    double g_ct = lp_spectral_commute_cond(&st->spectral, &ca->id, &cb->id);
    g = lp_cond_parallel(g, g_ct);
    double align = lp_cond_series(lp_spectral_basin_align(&st->spectral, &ca->id),
                                  lp_spectral_basin_align(&st->spectral, &cb->id));
    return lp_cond_series(g, align);
}
static int cand_by_id(const void *a, const void *b){
    return memcmp(&CAND_FD->c[((const Cand *)a)->cell].id, &CAND_FD->c[((const Cand *)b)->cell].id, 16);
}

void lp_program_readings_build(State *st, Field *fd, Bind *bind, Readings *R){
    R->h = lp_highway_map(NULL); R->cand = NULL; R->nc = 0; R->first = calloc((size_t)st->nocc + 1, sizeof(int));
    Bits active={0};
    for (int i=0;i<st->nocc;i++){
        memset(&bind[i],0,sizeof bind[i]);bind[i].choice=-1;
        if(st->composed[i] && st->role[i]>0.0)bit_set(st->pool, &active,i);
    }
    if(!R->h)return;
    /* Resolve a highway once per cell. Scatter the reading to all its
     * supported occurrences, then keep the original identity tie order. */
    lp_vec(Cand) *by_occ=lp_zalloc((size_t)st->nocc * sizeof *by_occ);
    for(int z=0;z<fd->n;z++){
        const Cell *x=&fd->c[z];
        int list;uint32_t slot;
        if((!x->routes[R_CLAIM] && !x->routes[R_LAYER]) ||
           !bit_count_and(&x->support,&active) || !lp_reading_of(R->h,&x->id,&list,&slot))continue;
        for(int w=0;w<position_words(st);w++){
            uint64_t live=bit_word(&active,w) & bit_word(&x->support,w);
            for(;live;live&=live-1){
                int i=64*w+__builtin_ctzll(live);
                Cand c={z,i,list,slot};
                lp_push(&by_occ[i],c);
                R->nc++;
            }
        }
    }
    R->cand=malloc(sizeof(Cand)*(size_t)R->nc);
    CAND_FD=fd;
    for(int i=0;i<st->nocc;i++){
        int n=(int)by_occ[i].n;
        bind[i].ncand=n;
        R->first[i+1]=R->first[i]+n;
        if(n>1)lp_sort(by_occ[i].v,(size_t)n,sizeof(Cand),cand_by_id);
        if(n)memcpy(R->cand+R->first[i],by_occ[i].v,sizeof(Cand)*(size_t)n);
        lp_vec_free(&by_occ[i]);
    }
    lp_free(by_occ);
    R->first[st->nocc] = R->nc;
}

/* Each candidate belongs to one occurrence. Visits and strand support
 * are fixed during orientation. Compatibility also depends on the
 * selected readings. When a choice changes, replay that fold in its
 * original order instead of subtracting rounded floating-point terms. */
typedef struct {
    double walks, compatibility;
    int strands;
} ReadingFold;

typedef struct { uint64_t pairs, replays; int workers; } ReadingWork;

/* A new or revised reading is a column of the compatibility calculation.
 * Advance every candidate, including candidates for later occurrences.
 * Each worker owns complete accumulators. No candidate-pair matrix and no
 * concurrent mutation of choices or shared occurrence sets. */
static void update_readings(const State *st,const Field *fd,const Bind *bind,const Readings *R,
                            ReadingFold *fold,int p,int previous,const int *active,int count,ReadingWork *work){
    if (!R->nc || !st->composed[p] || st->role[p]<=0.0) return;
    int chosen=bind[p].choice,workers=0;
    uint64_t pairs=0,replays=0;
    int lanes=omp_get_max_threads();
    if (lanes>R->nc) lanes=R->nc;
    #pragma omp parallel for schedule(static) num_threads(lanes) reduction(+:pairs,replays) reduction(max:workers)
    for (int a=0;a<R->nc;a++){
        const Cand *c=R->cand+a;
        if (c->occ==p) continue;
        workers=omp_get_num_threads();
        ReadingFold *f=fold+a;
        const Cell *x=fd->c+c->cell;
        if (previous<0) {
            f->walks+=st->role[p]*visits(st,&x->id,p);
            f->strands+=(int)bit_test(&x->support,p);
        }
        if (chosen<0) continue;
        double term=reading_compat(st,fd,R,c,R->cand+chosen)*st->role[p];
        pairs++;
        if (previous<0) { f->compatibility+=term; continue; }
        pairs++;
        if (term==reading_compat(st,fd,R,c,R->cand+previous)*st->role[p]) continue;
        replays++;
        double s=0.0;
        for (int at=0;at<count;at++){
            int j=active[at];
            if (j==c->occ) continue;
            if (j==p) s+=term;
            else {
                s+=reading_compat(st,fd,R,c,R->cand+bind[j].choice)*st->role[j];
                pairs++;
            }
        }
        f->compatibility=s;
    }
    work->pairs+=pairs; work->replays+=replays;
    if (work->workers<workers) work->workers=workers;
}

static int reading_for(const State *st, const Field *fd, const Bind *bind, const Readings *R,
                       const ReadingFold *fold, int i, double *score, int *level){
    double best = -1.0, bw = 0.0; int pick = -1, lvl = 0, bs = 0;
    for (int a = R->first[i]; a < R->first[i] + bind[i].ncand; a++) {
        const Cell *ca = &fd->c[R->cand[a].cell];
        const ReadingFold *f=fold+a;
        double s=f->compatibility;
        double align_a = lp_spectral_basin_align(&st->spectral, &ca->id);
        double prior_a = lp_cond_series(ca->force, align_a);
        double eff_s = s > 0.0 ? (s * align_a) : prior_a;
        double w=f->walks; int sn=f->strands;
        if (pick < 0 || eff_s > best + 1e-9) { best = eff_s; pick = a; lvl = 0; bw = w; bs = sn; }
        else if (fabs(eff_s - best) <= 1e-9 && best >= 0.0) {
            double tol = st->fw->sure * sqrt(w + bw);
            if (w > bw + tol || (!(bw > w + tol) && sn > bs)) { pick = a; lvl = 0; bw = w; bs = sn; }
            else if (!(bw > w + tol) && sn == bs) {
                lvl = 1;
            }
        } else if (st->spectral.ready && st->spectral.fiedler_mode >= 0 && pick >= 0 && fabs(eff_s - best) <= st->fw->top_within + 1e-6) {
            int64_t ia = lp_idmap_find(st->spectral.idx_of, &ca->id);
            int64_t ip = lp_idmap_find(st->spectral.idx_of, &fd->c[R->cand[pick].cell].id);
            /* Null modes distinguish components. Their arbitrary signs
             * cannot establish opposite readings within a basin. */
            size_t mode = (size_t)st->spectral.fiedler_mode;
            if (ia >= 0 && ip >= 0 &&
                *lp_idmap_value(st->spectral.idx_of,(size_t)ia) == *lp_idmap_value(st->spectral.idx_of,(size_t)ip) &&
                st->spectral.Y[(size_t)ia * (size_t)st->spectral.k + mode] * st->spectral.Y[(size_t)ip * (size_t)st->spectral.k + mode] < -1e-9) {
                lvl = 1;
            }
        }
    }
    *score = best > 0.0 ? best : 0.0; *level = lvl; return pick;
}

int lp_program_orient(State *st, Field *fd, Bind *bind, const Readings *R, int *nambig){
    *nambig = 0; if (!R->h) return 0;
    ReadingFold *fold=lp_zalloc((size_t)R->nc*sizeof *fold);
    ReadingWork work={0};
    int record=!(st->witness_scoped && st->nwitness_scope<=0);
    /* Re-elect only positions which have candidates. Advance reach for
     * every composed position, even when it has no reading of its own. */
    int *active=lp_alloc((size_t)st->nocc*sizeof *active),count=0;
    for (int p=0;p<st->nocc;p++) {
        int prior=count;
        if (bind[p].ncand) {
            bind[p].choice=reading_for(st,fd,bind,R,fold,p,&bind[p].score,&bind[p].level);
            active[count++]=p;
        }
        if (record) {
            pass_add(st,&st->occ[p]);
            if (bind[p].choice>=0) pass_add(st,&fd->c[R->cand[bind[p].choice].cell].id);
        }
        update_readings(st,fd,bind,R,fold,p,-1,active,count,&work);
        for (int at=0;at<prior;at++) {
            int j=active[at];
            int before=bind[j].choice;
            bind[j].choice=reading_for(st,fd,bind,R,fold,j,&bind[j].score,&bind[j].level);
            if (bind[j].choice!=before) update_readings(st,fd,bind,R,fold,j,before,active,count,&work);
        }
    }
    for (int round = 0; round < 8; round++) {
        int changed = 0;
        for (int at=0;at<count;at++) {
            int i=active[at];
            int before=bind[i].choice;
            bind[i].choice=reading_for(st,fd,bind,R,fold,i,&bind[i].score,&bind[i].level);
            if (bind[i].choice!=before) {
                update_readings(st,fd,bind,R,fold,i,before,active,count,&work);
                changed=1;
            }
        }
        if (!changed) break;
    }
    lp_free(active);
    lp_free(fold);
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out,"[TIME] orient candidates=%d pairs=%llu replays=%llu workers=%d\n",
                R->nc,(unsigned long long)work.pairs,(unsigned long long)work.replays,work.workers);
    int bound = 0;
    for (int i = 0; i < st->nocc; i++) {
        int owes = (bit_word(&st->open, i >> 6) >> (i & 63)) & 1;
        if (bind[i].choice >= 0) {
            bound += owes;
            if (bind[i].level && owes) (*nambig)++;
            bind[i].choice = R->cand[bind[i].choice].cell;
        }
    }
    return bound;
}
