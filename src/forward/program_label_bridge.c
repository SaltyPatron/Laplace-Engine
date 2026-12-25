/* Generic firmware-declared label/alias entity & property bridge.
 *
 * Resolves prompt surface anchors, multi-word spans, and attested derivational
 * relatives into language-tagged label tuples [lang, surface] (local BLAKE3,
 * zero DB trips), joins through firmware-declared `label_predicate` claims
 * ([entity, label|alias, [lang, surface]]) into catalog entities/properties,
 * intersects attested statements [S, P, O] in 1 or 2 hops where S/O and P cover
 * disjoint prompt obligations, and realizes catalog targets back into the
 * prompt's detected language via `label_predicate[0]`.
 *
 * Zero hardcoded entity IDs, property IDs, English strings, or relation names. */
#include "program_endpoints.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    lp_id  surf;
    Bits   sup;
    double qual;
} SurfCand;

typedef struct {
    lp_id     id;
    Bits      sup;
    double    conf;
    double    score;
    lp_id     label_claim;
} EntCand;

typedef struct {
    lp_id     target;
    lp_id     claim;
    lp_id     via;
    lp_id     rel;
    lp_id     binding_claim;
    Bits      sup;
    lp_rating r;
    double    conf;
    int       n_anc;
} BridgeHit;

static int cmp_ent_cand(const void *a, const void *b){
    const EntCand *x = a, *y = b;
    if (x->score != y->score) return x->score > y->score ? -1 : 1;
    if (x->conf != y->conf) return x->conf > y->conf ? -1 : 1;
    return memcmp(x->id.b, y->id.b, sizeof x->id.b);
}

static int cmp_bridge_hit(const void *a, const void *b){
    const BridgeHit *x = a, *y = b;
    if (x->n_anc != y->n_anc) return x->n_anc > y->n_anc ? -1 : 1;
    if (x->conf != y->conf) return x->conf > y->conf ? -1 : 1;
    return memcmp(x->target.b, y->target.b, sizeof x->target.b);
}

static void push_surf(const State *st, SurfCand **arr, size_t *n, size_t *cap,
                      lp_idmap *seen, const lp_id *surf, Bits sup, double qual){
    if (!surf || !bit_any(&sup)) return;
    bool fresh = false;
    size_t idx = lp_idmap_put(seen, surf, &fresh);
    if (!fresh) {
        size_t at = *(size_t *)lp_idmap_at(seen, idx);
        if (at < *n) {
            if (bit_count_and(&sup, &sup) > bit_count_and(&(*arr)[at].sup, &(*arr)[at].sup) ||
                (bit_count_and(&sup, &sup) == bit_count_and(&(*arr)[at].sup, &(*arr)[at].sup) && qual > (*arr)[at].qual)) {
                (*arr)[at].sup = sup;
                (*arr)[at].qual = qual;
            }
        }
        return;
    }
    lp_reserve((void **)arr, cap, *n + 1, sizeof **arr);
    *(size_t *)lp_idmap_at(seen, idx) = *n;
    (*arr)[(*n)++] = (SurfCand){ .surf = *surf, .sup = sup, .qual = qual };
}

static void push_ent(const State *st, EntCand **arr, size_t *n, size_t *cap,
                     const lp_id *id, Bits sup, double conf, double score, lp_id claim){
    for (size_t i = 0; i < *n; i++) {
        if (lp_id_eq(&(*arr)[i].id, id) && bit_equal(&(*arr)[i].sup, &sup)) {
            if (score > (*arr)[i].score || (score == (*arr)[i].score && conf > (*arr)[i].conf)) {
                (*arr)[i].conf = conf;
                (*arr)[i].score = score;
                (*arr)[i].label_claim = claim;
            }
            return;
        }
    }
    lp_reserve((void **)arr, cap, *n + 1, sizeof **arr);
    (*arr)[(*n)++] = (EntCand){ .id = *id, .sup = sup, .conf = conf, .score = score, .label_claim = claim };
}

static void push_hit(const State *st, const Bits *anc, BridgeHit **arr, size_t *n, size_t *cap,
                     const BridgeHit *cand){
    for (size_t i = 0; i < *n; i++) {
        if (lp_id_eq(&(*arr)[i].target, &cand->target)) {
            int had_new = bit_count_and(&cand->sup, anc) > bit_count_and(&(*arr)[i].sup, &cand->sup);
            if (!lp_id_eq(&(*arr)[i].claim, &cand->claim) && had_new) {
                /* Distinct attested statements converging on the same target entity
                 * form a conjunctive intersection covering the union of their anchors. */
                bit_union(st->pool, &(*arr)[i].sup, &cand->sup);
                (*arr)[i].n_anc = bit_count_and(&(*arr)[i].sup, anc);
                (*arr)[i].conf = lp_cond_series((*arr)[i].conf, cand->conf);
                if (cand->conf > (*arr)[i].conf) {
                    (*arr)[i].claim = cand->claim;
                    (*arr)[i].via = cand->via;
                    (*arr)[i].rel = cand->rel;
                    (*arr)[i].r = cand->r;
                }
            } else if (cand->n_anc > (*arr)[i].n_anc ||
                       (cand->n_anc == (*arr)[i].n_anc && cand->conf > (*arr)[i].conf)) {
                (*arr)[i] = *cand;
            }
            return;
        }
    }
    lp_reserve((void **)arr, cap, *n + 1, sizeof **arr);
    (*arr)[(*n)++] = *cand;
}

int lp_program_label_bridge(State *st, Field *fd, const lp_highway *hw, const Bits *target_occ){
    if (!st || !st->pg || !st->fw || !fd || !target_occ) return 0;
    const Firmware *fw = st->fw;
    if (fw->nlabel_predicate <= 0 || st->nlang <= 0 || envelope_hit(st)) return 0;

    Bits anc = *target_occ;
    bit_intersect(st->pool, &anc, &st->open);
    int total_anc = bit_count_and(&anc, &anc);
    if (total_anc < 2) return 0;

    /* Step 1: Collect prompt anchors, multi-word spans, and attested derivational
     * relatives (e.g. inflected verb -> base lemma -> attested actor/agent via
     * firmware-declared lateral/activity relations) with their exact support bits. */
    SurfCand *surfs = NULL;
    size_t nsurf = 0, surf_cap = 0;
    lp_idmap *surf_seen = lp_idmap_sized(sizeof(size_t));

    for (int i = 0; i < st->nocc; i++) {
        if (!bit_test(&anc, i) || !st->composed[i] || st->polarity[i] < 0) continue;
        Bits b = {0};
        bit_set(st->pool, &b, i);
        push_surf(st, &surfs, &nsurf, &surf_cap, surf_seen, &st->occ[i], b, 1.0);
        if (st->has_occ_lower[i])
            push_surf(st, &surfs, &nsurf, &surf_cap, surf_seen, &st->occ_lower[i], b, 0.95);
    }

    for (int s = 0; s < st->nspans; s++) {
        if (st->spans[s].length < 2 || st->spans[s].length > 9) continue;
        Bits sp = st->spans[s].support;
        bit_intersect(st->pool, &sp, &anc);
        int cnt = bit_count_and(&sp, &sp);
        if (cnt >= 1) {
            double q = (cnt >= 2) ? 1.15 : 0.90;
            push_surf(st, &surfs, &nsurf, &surf_cap, surf_seen, &st->spans[s].id, sp, q);
        }
    }

    /* Pull 1-hop attested base forms already in fd (e.g. wrote -> write) and,
     * for direct verbal anchors, probe attested actor/derivation relatives
     * via firmware-declared lateral/activity relations. */
    const lp_bank *upos_bank = hw ? lp_highway_bank(hw, "upos") : NULL;
    const lp_tier0_record *verb_rec = (upos_bank && upos_bank->list)
        ? lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_VERB) : NULL;
    typedef struct { lp_id id, rel; Bits sup; double conf; } BaseForm;
    BaseForm *bases = NULL;
    size_t nbase = 0, base_cap = 0;
    lp_idmap *base_seen = lp_idmap_new();
    for (int z = 0; z < fd->n; z++) {
        const Cell *x = &fd->c[z];
        if (!x->has_r || x->segment || x->hub || !lp_is_uax29_word_atom_id(&x->id)) continue;
        if (hw && lp_highway_contains(hw, &x->id)) continue;
        Bits xs = x->support;
        bit_intersect(st->pool, &xs, &anc);
        if (bit_count_and(&xs, &xs) != 1) continue;
        double c = lp_confidence(&x->r, fw->k);
        if (!(c > 0.0)) continue;
        if (is_lateral_hop_rel(st, &x->rel)) {
            push_surf(st, &surfs, &nsurf, &surf_cap, surf_seen, &x->id, xs, 0.80 * c);
            int is_verb_anc = 0;
            for (int i = 0; i < st->nocc && !is_verb_anc; i++) {
                if (!bit_test(&xs, i)) continue;
                if (verb_rec && lp_id_eq(&st->role_read[i], &verb_rec->id)) is_verb_anc = 1;
            }
            if (x->layer == 0 && is_verb_anc && nbase < 16u) {
                bool fresh = false;
                lp_idmap_put(base_seen, &x->id, &fresh);
                if (fresh) {
                    lp_reserve((void **)&bases, &base_cap, nbase + 1, sizeof *bases);
                    bases[nbase++] = (BaseForm){ .id = x->id, .rel = x->rel, .sup = xs, .conf = c };
                }
            }
        }
    }
    lp_idmap_free(base_seen);

    /* Expand attested base forms across their own lateral relation (e.g. [writer, lemma, write])
     * and firmware-declared activity relations (e.g. [author, CapableOf, write]) in 1 probe. */
    if (nbase > 0 && require_probes(st, 1)) {
        lp_id *bkeys = lp_alloc(nbase * sizeof *bkeys);
        for (size_t i = 0; i < nbase; i++) bkeys[i] = bases[i].id;
        lp_idmap *rels = lp_idmap_new();
        for (size_t i = 0; i < nbase; i++) lp_idmap_put(rels, &bases[i].rel, NULL);
        for (int a = 0; a < fw->nactivity; a++) lp_idmap_put(rels, &fw->id.activity[a], NULL);
        EndpointRows rel_rows = read_filtered_endpoints(st, bkeys, (int)nbase,
            lp_idmap_keys(rels), (int)lp_idmap_count(rels));
        lp_idmap_free(rels);
        lp_free(bkeys);

        Ids pts = {0};
        for (int r = 0; r < rel_rows.n && nsurf < 128u; r++) {
            int s = rel_rows.rows[r].src;
            if (s < 0 || (size_t)s >= nbase || !rel_rows.rows[r].claim || !rel_rows.rows[r].stood) continue;
            path_into(&pts, endpoint_path(&rel_rows.rows[r]));
            if (pts.n != 3) continue;
            int other = lp_tuple_other(pts.v, pts.n, &bases[s].id);
            if (other != 0) continue; /* [actor/derived_form, rel, base_lemma] */
            if (!lp_is_uax29_word_atom_id(&pts.v[0])) continue;
            if (hw && lp_highway_contains(hw, &pts.v[0])) continue;
            double ec = lp_confidence(&rel_rows.rows[r].r, fw->k);
            if (ec > 0.0)
                push_surf(st, &surfs, &nsurf, &surf_cap, surf_seen, &pts.v[0], bases[s].sup, 0.70 * lp_cond_series(bases[s].conf, ec));
        }
        lp_vec_free(&pts);
        release_endpoint_rows(&rel_rows);
    }
    lp_free(bases);
    lp_idmap_free(surf_seen);

    if (nsurf == 0 || envelope_hit(st)) { lp_free(surfs); return 0; }
    if (nsurf > 128u) nsurf = 128u;

    /* Step 2: Compose [lang, surface] label IDs locally and look up [E, label|alias, [lang, surface]]. */
    int nlang_use = st->nlang < 2 ? st->nlang : 2;
    size_t nlbl = nsurf * (size_t)nlang_use;
    lp_id *lbl_ids = lp_alloc(nlbl * sizeof *lbl_ids);
    size_t *lbl_surf = lp_alloc(nlbl * sizeof *lbl_surf);
    size_t li_at = 0;
    for (size_t si = 0; si < nsurf; si++) {
        for (int y = 0; y < nlang_use; y++) {
            lp_id pair[2] = { st->lang[y], surfs[si].surf };
            lp_id_compose(pair, 2, &lbl_ids[li_at]);
            lbl_surf[li_at] = si;
            li_at++;
        }
    }

    /* Pre-filter large candidate sets against entity PK (~1.5 ms) so
     * nonexistent label tuples never touch GIN claim postings; small sets
     * (<= 16 keys) go straight to read_filtered_endpoints without spending an extra probe. */
    size_t nlive = nlbl;
    if (!st->witness_scoped && nlbl > 16u && require_probes(st, 1)) {
        uint8_t *lbl_has = lp_zalloc(nlbl);
        posting_stats_of(st->pg, lbl_ids, (int)nlbl, NULL, lbl_has, NULL);
        st->trips++; st->work.db_probes++;
        st->work.rows_scanned += (uint64_t)nlbl;
        nlive = 0;
        for (size_t k = 0; k < nlbl; k++) {
            if (lbl_has[k]) {
                lbl_ids[nlive] = lbl_ids[k];
                lbl_surf[nlive] = lbl_surf[k];
                nlive++;
            }
        }
        lp_free(lbl_has);
    }

    EntCand *ents = NULL;
    size_t nent = 0, ent_cap = 0;
    if (nlive > 0 && require_probes(st, 1)) {
        EndpointRows lrows = read_filtered_endpoints(st, lbl_ids, (int)nlive,
            fw->id.label_rel, fw->nlabel_predicate);
        Ids pts = {0};
        for (int r = 0; r < lrows.n; r++) {
            int src = lrows.rows[r].src;
            if (src < 0 || (size_t)src >= nlive || !lrows.rows[r].claim || !lrows.rows[r].stood) continue;
            path_into(&pts, endpoint_path(&lrows.rows[r]));
            if (pts.n != 3 || !lp_id_eq(&pts.v[2], &lbl_ids[src])) continue;
            if (lp_id_eq(&pts.v[0], &st->prompt) || lp_id_eq(&pts.v[0], &st->handle)) continue;
            double ec = lp_confidence(&lrows.rows[r].r, fw->k);
            if (!(ec > 0.0)) continue;
            int is_primary = lp_id_eq(&pts.v[1], &fw->id.label_rel[0]);
            size_t si = lbl_surf[src];
            double sc = ec * (is_primary ? 1.0 : 0.90) * surfs[si].qual;
            push_ent(st, &ents, &nent, &ent_cap, &pts.v[0], surfs[si].sup, ec, sc, lrows.rows[r].entity);
        }
        lp_vec_free(&pts);
        release_endpoint_rows(&lrows);
    }
    lp_free(lbl_ids);
    lp_free(lbl_surf);
    lp_free(surfs);

    if (nent < 2u || envelope_hit(st)) { lp_free(ents); return 0; }
    lp_sort(ents, nent, sizeof *ents, cmp_ent_cand);

    /* Keep top-6 highest-standing catalog entities per distinct prompt support mask. */
    EntCand *kept = lp_alloc(nent * sizeof *kept);
    size_t nkept = 0;
    for (size_t i = 0; i < nent && nkept < 48u; i++) {
        int same_sup = 0;
        for (size_t j = 0; j < nkept; j++) {
            if (bit_equal(&kept[j].sup, &ents[i].sup)) same_sup++;
        }
        if (same_sup < 6) kept[nkept++] = ents[i];
    }
    lp_free(ents);
    if (nkept < 2u) { lp_free(kept); return 0; }

    /* Unique resolved entity IDs serve both as endpoint keys and as filtered predicate keys. */
    lp_idmap *emap = lp_idmap_new();
    for (size_t i = 0; i < nkept; i++) lp_idmap_put(emap, &kept[i].id, NULL);
    const lp_id *ekeys = lp_idmap_keys(emap);
    int nekeys = (int)lp_idmap_count(emap);

    /* Step 3: Intersect statements [S, P, O] where endpoint and predicate cover
     * disjoint prompt obligations (1-hop direct + bounded 2-hop composition). */
    BridgeHit *hits = NULL;
    size_t nhits = 0, hit_cap = 0;
    BridgeHit *inter = NULL;
    size_t ninter = 0, inter_cap = 0;

    if (nekeys >= 2 && require_probes(st, 1)) {
        EndpointRows srows = read_filtered_endpoints(st, ekeys, nekeys, ekeys, nekeys);
        BridgeHit *edges = NULL;
        size_t nedges = 0, edge_cap = 0;
        Ids pts = {0};
        for (int r = 0; r < srows.n; r++) {
            if (!srows.rows[r].claim || !srows.rows[r].stood) continue;
            path_into(&pts, endpoint_path(&srows.rows[r]));
            if (pts.n != 3) continue;
            double stmt_c = lp_confidence(&srows.rows[r].r, fw->k);
            if (!(stmt_c > 0.0)) continue;
            for (size_t pi = 0; pi < nkept; pi++) {
                if (!lp_id_eq(&kept[pi].id, &pts.v[1])) continue;
                for (int side = 0; side < 2; side++) {
                    const lp_id *end_id = side == 0 ? &pts.v[0] : &pts.v[2];
                    const lp_id *tgt_id = side == 0 ? &pts.v[2] : &pts.v[0];
                    if (lp_id_eq(tgt_id, &pts.v[1]) || lp_id_eq(tgt_id, end_id)) continue;
                    for (size_t ei = 0; ei < nkept; ei++) {
                        if (!lp_id_eq(&kept[ei].id, end_id)) continue;
                        if (bit_count_and(&kept[ei].sup, &kept[pi].sup) > 0) continue;
                        Bits comb = kept[ei].sup;
                        bit_union(st->pool, &comb, &kept[pi].sup);
                        int n_anc = bit_count_and(&comb, &anc);
                        if (n_anc < 2) continue;
                        double cc = lp_cond_series(lp_cond_series(kept[ei].conf, kept[pi].conf), stmt_c);
                        if (side == 0) cc = lp_cond_parallel(cc, 0.01 * cc); /* mild preference for forward [S,P,O] */
                        lp_reserve((void **)&edges, &edge_cap, nedges + 1, sizeof *edges);
                        edges[nedges++] = (BridgeHit){
                            .target = *tgt_id, .claim = srows.rows[r].entity,
                            .via = *end_id, .rel = pts.v[1], .binding_claim = kept[ei].label_claim,
                            .sup = comb, .r = srows.rows[r].r, .conf = cc, .n_anc = n_anc
                        };
                    }
                }
            }
        }
        lp_vec_free(&pts);
        release_endpoint_rows(&srows);
        /* Sort highest-standing statements first so strong entities (e.g. Q90 Paris)
         * establish each anchor pair before weaker homonyms can arrive. */
        if (nedges > 1u) lp_sort(edges, nedges, sizeof *edges, cmp_bridge_hit);
        for (size_t e = 0; e < nedges; e++)
            push_hit(st, &anc, &inter, &ninter, &inter_cap, &edges[e]);
        lp_free(edges);
        for (size_t i = 0; i < ninter; i++) {
            if (inter[i].n_anc >= total_anc) push_hit(st, &anc, &hits, &nhits, &hit_cap, &inter[i]);
        }
    }

    /* Hop 2: if no single statement covered every prompt anchor, first verify
     * conjunctive type/class constraints on intermediate entities (e.g.
     * [inter, P31, country]) via indexed goal probes, then compose across
     * remaining uncovered predicate entities. */
    if (nhits == 0 && ninter > 0 && !envelope_hit(st)) {
        lp_sort(inter, ninter, sizeof *inter, cmp_bridge_hit);
        size_t n2 = ninter < 8u ? ninter : 8u;
        lp_id *ikeys = lp_alloc(n2 * sizeof *ikeys);
        for (size_t i = 0; i < n2; i++) ikeys[i] = inter[i].target;

        /* Conjunctive endpoint constraints in 1 batched GIN probe: pick up to 2 top
         * catalog entities per distinct uncovered support mask (capped at 12 goals). */
        size_t goal_idx[12];
        lp_id goal_ids[12];
        size_t ngoal = 0;
        for (size_t ki = 0; ki < nkept && ngoal < 12u; ki++) {
            int disjoint_any = 0;
            for (size_t s = 0; s < n2 && !disjoint_any; s++) {
                if (bit_count_and(&inter[s].sup, &kept[ki].sup) == 0) disjoint_any = 1;
            }
            if (!disjoint_any) continue;
            int dup_id = 0, same_sup = 0;
            for (size_t g = 0; g < ngoal; g++) {
                if (lp_id_eq(&goal_ids[g], &kept[ki].id)) dup_id = 1;
                if (bit_equal(&kept[goal_idx[g]].sup, &kept[ki].sup)) same_sup++;
            }
            if (dup_id || same_sup >= 2) continue;
            goal_idx[ngoal] = ki;
            goal_ids[ngoal] = kept[ki].id;
            ngoal++;
        }
        if (ngoal > 0 && !envelope_hit(st) && require_probes(st, 1)) {
            EndpointRows grows = read_opposite_endpoints(st, ikeys, (int)n2, goal_ids, (int)ngoal);
            Ids gpts = {0};
            uint8_t *matched = lp_zalloc(n2 * ngoal);
            double *best_gc = lp_zalloc(n2 * ngoal * sizeof *best_gc);
            for (int r = 0; r < grows.n; r++) {
                int s = grows.rows[r].src;
                if (s < 0 || (size_t)s >= n2 || !grows.rows[r].claim || !grows.rows[r].stood) continue;
                path_into(&gpts, endpoint_path(&grows.rows[r]));
                if (gpts.n != 3 || !lp_id_eq(&gpts.v[0], &inter[s].target) || !head_read(fw, gpts.v, 3)) continue;
                double c = lp_confidence(&grows.rows[r].r, fw->k);
                if (!(c > 0.0)) continue;
                for (size_t g = 0; g < ngoal; g++) {
                    if (!lp_id_eq(&gpts.v[2], &goal_ids[g])) continue;
                    const EntCand *gc_ent = &kept[goal_idx[g]];
                    if (bit_count_and(&inter[s].sup, &gc_ent->sup) > 0) continue;
                    size_t cell_i = (size_t)s * ngoal + g;
                    if (!matched[cell_i] || c > best_gc[cell_i]) {
                        matched[cell_i] = 1;
                        best_gc[cell_i] = c;
                    }
                }
            }
            for (size_t s = 0; s < n2; s++) {
                for (size_t g = 0; g < ngoal; g++) {
                    size_t cell_i = s * ngoal + g;
                    if (!matched[cell_i]) continue;
                    const EntCand *gc_ent = &kept[goal_idx[g]];
                    if (bit_count_and(&inter[s].sup, &gc_ent->sup) > 0) continue;
                    bit_union(st->pool, &inter[s].sup, &gc_ent->sup);
                    inter[s].n_anc = bit_count_and(&inter[s].sup, &anc);
                    inter[s].conf = lp_cond_series(inter[s].conf, lp_cond_series(gc_ent->conf, best_gc[cell_i]));
                }
            }
            lp_free(matched);
            lp_free(best_gc);
            lp_vec_free(&gpts);
            release_endpoint_rows(&grows);
        }

        /* Promote any constraint-verified intermediate entity that already covers all anchors. */
        for (size_t s = 0; s < n2; s++) {
            if (inter[s].n_anc >= total_anc) push_hit(st, &anc, &hits, &nhits, &hit_cap, &inter[s]);
        }

        if (nhits == 0 && !envelope_hit(st)) {
            /* Only pass predicate candidates whose support is disjoint from at least
             * one intermediate entity — never re-scan already-covered Hop-1 predicates. */
            lp_idmap *rem_map = lp_idmap_new();
            for (size_t ki = 0; ki < nkept; ki++) {
                int disj = 0;
                for (size_t s = 0; s < n2 && !disj; s++)
                    if (bit_count_and(&inter[s].sup, &kept[ki].sup) == 0) disj = 1;
                if (disj) lp_idmap_put(rem_map, &kept[ki].id, NULL);
            }
            int nrem = (int)lp_idmap_count(rem_map);
            if (nrem > 0 && require_probes(st, 1)) {
                EndpointRows srows2 = read_filtered_endpoints(st, ikeys, (int)n2,
                    lp_idmap_keys(rem_map), nrem);
                Ids pts = {0};
                for (int r = 0; r < srows2.n; r++) {
                    int s = srows2.rows[r].src;
                    if (s < 0 || (size_t)s >= n2 || !srows2.rows[r].claim || !srows2.rows[r].stood) continue;
                    path_into(&pts, endpoint_path(&srows2.rows[r]));
                    if (pts.n != 3) continue;
                    double stmt_c = lp_confidence(&srows2.rows[r].r, fw->k);
                    if (!(stmt_c > 0.0)) continue;
                    const lp_id *tgt_id = lp_id_eq(&pts.v[0], &inter[s].target) ? &pts.v[2]
                                        : (lp_id_eq(&pts.v[2], &inter[s].target) ? &pts.v[0] : NULL);
                    if (!tgt_id || lp_id_eq(tgt_id, &inter[s].via)) continue;
                    /* Reject same-predicate co-value reversal (S --P--> V <--P-- S2,
                     * e.g. Malawi --P625--> Q2(Earth) <--P625-- Chamber of Deputies)
                     * and reject raw URI globe/reference nodes as Hop-2 join bridges. */
                    if (lp_id_eq(&pts.v[1], &inter[s].rel)) continue;
                    if (st->rd) {
                        char *itxt = reader_text(st->rd, &inter[s].target, 48);
                        int is_uri = itxt && lp_program_is_raw_uri_artifact(itxt, strlen(itxt), st->prompt_text, st->prompt_len);
                        free(itxt);
                        if (is_uri) continue;
                    }
                    for (size_t pi = 0; pi < nkept; pi++) {
                        if (!lp_id_eq(&kept[pi].id, &pts.v[1])) continue;
                        if (bit_count_and(&inter[s].sup, &kept[pi].sup) > 0) continue;
                        Bits comb = inter[s].sup;
                        bit_union(st->pool, &comb, &kept[pi].sup);
                        int n_anc = bit_count_and(&comb, &anc);
                        if (n_anc <= inter[s].n_anc) continue;
                        double cc = lp_cond_series(lp_cond_series(inter[s].conf, kept[pi].conf), stmt_c);
                        BridgeHit h = {
                            .target = *tgt_id, .claim = srows2.rows[r].entity,
                            .via = inter[s].target, .rel = pts.v[1], .binding_claim = inter[s].claim,
                            .sup = comb, .r = srows2.rows[r].r, .conf = cc, .n_anc = n_anc
                        };
                        if (n_anc >= total_anc) push_hit(st, &anc, &hits, &nhits, &hit_cap, &h);
                    }
                }
                lp_vec_free(&pts);
                release_endpoint_rows(&srows2);
            }
            lp_idmap_free(rem_map);
        }
        lp_free(ikeys);
    }

    lp_idmap_free(emap);
    lp_free(kept);
    lp_free(inter);

    if (nhits == 0 || envelope_hit(st)) { lp_free(hits); return 0; }
    lp_sort(hits, nhits, sizeof *hits, cmp_bridge_hit);
    if (nhits > 12u) nhits = 12u;

    /* Step 4: Realize catalog target IDs back into prompt language via label_predicate[0]. */
    lp_id *tids = lp_alloc(nhits * sizeof *tids);
    for (size_t i = 0; i < nhits; i++) tids[i] = hits[i].target;

    lp_id *realized = lp_zalloc(nhits * sizeof *realized);
    uint8_t *has_any_label = lp_zalloc(nhits);
    uint8_t *has_inlang = lp_zalloc(nhits);

    if (st->rd && require_probes(st, 1)) {
        EndpointRows trows = read_filtered_endpoints(st, tids, (int)nhits, &fw->id.label_rel[0], 1);
        Ids lbl_objs = {0};
        Ids pts = {0};
        for (int r = 0; r < trows.n; r++) {
            int s = trows.rows[r].src;
            if (s < 0 || (size_t)s >= nhits || !trows.rows[r].claim || !trows.rows[r].stood) continue;
            path_into(&pts, endpoint_path(&trows.rows[r]));
            if (pts.n != 3 || !lp_id_eq(&pts.v[0], &tids[s])) continue;
            has_any_label[s] = 1;
            lp_push(&lbl_objs, pts.v[2]);
        }
        if (lbl_objs.n > 0) {
            uint64_t r0 = reader_trips(st->rd);
            reader_prefetch_direct(st->rd, lbl_objs.v, lbl_objs.n);
            uint64_t rt = reader_trips(st->rd) - r0;
            st->trips += rt; st->work.db_probes += rt;
        }
        lp_vec_free(&lbl_objs);

        double *best_lr = lp_zalloc(nhits * sizeof *best_lr);
        for (int r = 0; r < trows.n; r++) {
            int s = trows.rows[r].src;
            if (s < 0 || (size_t)s >= nhits || !trows.rows[r].claim || !trows.rows[r].stood) continue;
            path_into(&pts, endpoint_path(&trows.rows[r]));
            if (pts.n != 3 || !lp_id_eq(&pts.v[0], &tids[s])) continue;
            lp_id p2[2];
            if (reader_parts(st->rd, &pts.v[2], p2, 2) != 2) continue;
            int lang_ok = 0;
            for (int y = 0; y < st->nlang && !lang_ok; y++) lang_ok = lp_id_eq(&p2[0], &st->lang[y]);
            if (!lang_ok) continue;
            double lc = lp_confidence(&trows.rows[r].r, fw->k);
            if (!has_inlang[s] || lc > best_lr[s]) {
                best_lr[s] = lc;
                realized[s] = p2[1];
                has_inlang[s] = 1;
            }
        }
        for (size_t i = 0; i < nhits; i++) {
            if (has_inlang[i] && best_lr[i] > 0.0)
                hits[i].conf = lp_cond_series(hits[i].conf, best_lr[i]);
        }
        lp_free(best_lr);
        lp_vec_free(&pts);
        release_endpoint_rows(&trows);
    }
    lp_free(tids);

    if (lp_program_cli_times && st->trace_out) {
        fprintf(st->trace_out, "[TIME] label_bridge anc=%d nkept=%zu ninter=%zu nhits=%zu\n",
                total_anc, nkept, ninter, nhits);
        for (size_t i = 0; i < nhits && i < 6u; i++) {
            char hx[33], rhx[33];
            lp_id_hex(&hits[i].target, hx);
            lp_id_hex(&realized[i], rhx);
            fprintf(st->trace_out, "[TIME]   hit[%zu] target=%s n_anc=%d conf=%.3e inlang=%u real=%s\n",
                    i, hx, hits[i].n_anc, hits[i].conf, (unsigned)has_inlang[i], rhx);
        }
    }

    int added = 0;
    for (size_t i = 0; i < nhits; i++) {
        lp_id ans_id = { { 0 } };
        if (has_inlang[i]) ans_id = realized[i];
        else if (!has_any_label[i] && lp_program_is_realizable_id(st, hw, &hits[i].target))
            ans_id = hits[i].target;
        else continue;
        if (lp_id_eq(&ans_id, &(lp_id){{0}}) || lp_id_eq(&ans_id, &st->prompt) || lp_id_eq(&ans_id, &st->handle))
            continue;
        if (lp_idmap_find(st->occurrence_keys, &ans_id) >= 0) continue;

        Cell *x = cell(fd, &ans_id);
        x->layer = fw->rounds;
        x->lateral_hop = 0;
        x->onward = ROUTE_OPEN;
        x->inlang = 1;
        x->routes[R_LAYER]++;
        x->force = lp_cond_parallel(x->force, hits[i].conf);
        bit_union(st->pool, &x->support, &hits[i].sup);
        bit_union(st->pool, &x->direct_support, &hits[i].sup);
        if (!x->has_r || hits[i].conf > x->chain_conf) {
            x->r = hits[i].r;
            x->has_r = 1;
            x->via = hits[i].via;
            x->rel = hits[i].rel;
            x->claim_id = hits[i].claim;
            x->chain_conf = hits[i].conf;
        }
        int cur_ev = bit_count_and(&x->evidence_support, &st->open);
        int new_ev = bit_count_and(&hits[i].sup, &st->open);
        if (new_ev > cur_ev || (new_ev == cur_ev && hits[i].conf > x->evidence_conf)) {
            x->evidence = hits[i].claim;
            x->evidence_support = hits[i].sup;
            x->evidence_conf = hits[i].conf;
            x->evidence_predicate = 1;
            x->binding_claim = hits[i].binding_claim;
            x->lexical_concept = has_inlang[i] ? hits[i].target : (lp_id){{0}};
        }
        cell_note_head(x, &hits[i].rel);
        added++;
    }

    lp_free(realized);
    lp_free(has_any_label);
    lp_free(has_inlang);
    lp_free(hits);
    return added;
}
