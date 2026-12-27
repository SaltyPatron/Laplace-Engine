#include "program_stages.h"
#include "program_evidence.h"
#include <limits.h>

/* Apply the user's confidence floor to the actual terminal claim. Path
 * conductance includes hop and branching costs and remains an election
 * signal. A navigation standing may belong to an entirely different claim. */
static int terminal_standings(State *st, const Field *fd, Prop *pp, int n){
    const double floor = st->fw->confidence_floor;
    if (!st->pg || !(floor > 0.0) || !n) return n;
    lp_idmap *missing = lp_idmap_new();
    int *index = lp_alloc((size_t)n * sizeof *index);
    int kept = 0;
    for (int i = 0; i < n; i++) {
        Prop p = pp[i];
        int row = -1;
        if (p.kind == P_CHAIN) {
            const Cell *x = fd->m ? cell_find(fd, &p.id) : NULL;
            lp_id proof = p.chain_claim;
            if (lp_id_eq(&proof, &(lp_id){{0}}) && x) proof = x->evidence;
            if (lp_id_eq(&proof, &(lp_id){{0}})) continue;
            if (lp_ordered_evidence(x, proof)) {
                if (!(x->evidence_conf >= floor)) continue;
            } else if (x && x->has_r && lp_id_eq(&proof, &x->claim_id)) {
                if (!(lp_confidence(&x->r, st->fw->k) >= floor)) continue;
            } else {
                lp_idmap_put(missing, &proof, NULL);
                row = (int)lp_idmap_find(missing, &proof);
            }
        }
        index[kept] = row;
        pp[kept++] = p;
    }
    const size_t count = lp_idmap_count(missing);
    if (count) {
        lp_rating *ratings = lp_zalloc(count * sizeof *ratings);
        uint8_t *has = lp_zalloc(count);
        for (size_t at = 0; at < count; ) {
            if (!require_probes(st, 1)) { kept = 0; break; }
            size_t len = count - at;
            if (len > DB_ID_WINDOW) len = DB_ID_WINDOW;
            standings_of_ids(st->pg, lp_idmap_keys(missing) + at, (int)len,
                             st->witness_scope, st->nwitness_scope, st->witness_scoped,
                             ratings + at, NULL, has + at);
            st->work.db_probes++;
            st->trips++;
            for (size_t j = at; j < at + len; j++) st->work.rows_scanned += has[j] != 0;
            at += len;
        }
        int out = 0;
        for (int i = 0; i < kept; i++) {
            int r = index[i];
            if (r < 0 || (has[r] && lp_confidence(ratings + r, st->fw->k) >= floor))
                pp[out++] = pp[i];
        }
        kept = out;
        lp_free(has);
        lp_free(ratings);
    }
    lp_idmap_free(missing);
    lp_free(index);
    return kept;
}

int lp_stage_propose(StepState *ss){
    State *st = ss->st;
    const LpForwardRequest *req = ss->req;
    Field *fd = ss->fd;
    const lp_highway *hw = ss->hw;
    Firmware *fw = ss->fw_ptr;

    double step_mean_r = lp_mean_composed_role(st);
    ss->anchor_mask = (Bits){0};
    ss->content_mask = (Bits){0};
    ss->coord_single_clause = 0;
    if (ss->prompt_was_coordinated && bit_count_and(&st->open, &ss->init_operand_mask) > 0) {
        ss->anchor_mask = st->open;
        bit_intersect(st->pool, &ss->anchor_mask, &ss->init_operand_mask);
        if (fw->combine_clauses && bit_count_and(&ss->anchor_mask, &ss->anchor_mask) >= 2) {
            for (int i = 0; i < st->nocc; i++) {
                if (bit_test(&ss->anchor_mask, i)) {
                    bit_set(st->pool, &ss->content_mask, i);
                    ss->coord_single_clause = 1;
                    break;
                }
            }
        } else {
            ss->content_mask = ss->anchor_mask;
        }
    } else {
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i] || !bit_test(&st->open, i)) continue;
            if (lp_is_anchor_occ(st, i, step_mean_r)) {
                bit_set(st->pool, &ss->anchor_mask, i);
                bit_set(st->pool, &ss->content_mask, i);
            }
        }
    }
    if (!bit_count_and(&ss->anchor_mask, &ss->anchor_mask)) {
        for (int i = 0; i < st->nocc; i++) {
            if (st->composed[i] && bit_test(&st->open, i)) {
                bit_set(st->pool, &ss->anchor_mask, i);
                bit_set(st->pool, &ss->content_mask, i);
            }
        }
    }
    if (!bit_count_and(&ss->content_mask, &ss->content_mask)) ss->content_mask = ss->anchor_mask;
    ss->clause_operands = ss->content_mask;
    int shared_clause = bit_count_and(&ss->shared, &st->open) > 0 &&
                        bit_count_and(&ss->content_mask, &ss->init_operand_mask) > 0;
    if (shared_clause) {
        bit_union(st->pool, &ss->content_mask, &ss->shared);
        ss->anchor_mask = ss->content_mask;
    }
    int multi_anc_prompt = bit_count_and(&ss->content_mask, &ss->content_mask) >= 2;

    Next *nx = NULL;
    int nn = 0;
    ss->joint = shared_clause || !ss->nemit;
    if (!ss->projection->active && !ss->step_in_memory_frontier && !envelope_hit(st)) {
        int first = ss->joint ? lp_program_suffix_first(st, ss->content_mask) : ss->ordered_first;
        if (ss->step == 0 && ss->early_first >= 0 && first == ss->early_first) {
            nn = ss->early_count; nx = ss->early_next; ss->early_next = NULL;
        } else nn = follows(st, &nx, first);
    }
    size_t pcap = ss->projection->active ? 1 : (size_t)fd->n + (size_t)nn + (size_t)st->nocc + 1;
    Prop *pp = NULL;
    size_t allocated = 0;
    lp_reserve((void **)&pp, &allocated, pcap, sizeof *pp);
    int np = 0;
    if (ss->projection->active) {
        pp[np++] = ss->projection->proposal;
    } else {
        lp_idmap *proposed_ids = lp_idmap_new();
        for (int i = 0; i < nn; i++) {
            if (!lp_program_is_realizable_id(st, hw, &nx[i].id)) continue;
            if (lp_idmap_find(ss->skipped, &nx[i].id) >= 0) continue;
            int recent_dup = 0;
            for (int k = ss->nemit > 4 ? ss->nemit - 4 : 0; k < ss->nemit && !recent_dup; k++)
                recent_dup = lp_id_eq(&st->emitted.v[k], &nx[i].id);
            if (recent_dup) continue;
            lp_idmap_put(proposed_ids, &nx[i].id, NULL);
            Prop p; memset(&p, 0, sizeof p);
            p.id = nx[i].id; p.kind = P_FOLLOW; p.cont = nx[i].len; p.times = nx[i].times; p.occ = -1; p.shape = INFINITY; p.path_cost = INFINITY;
            p.ordered_path = nx[i].path;
            const Cell *x = cell_find(fd, &nx[i].id);
            if (x) { p.conf = x->has_r ? lp_confidence(&x->r, fw->k) : 0.0; p.path_cost = x->cost; p.best_pos = x->best_pos; }
            lp_program_weigh_prop(st, fd, hw, &ss->content_mask, multi_anc_prompt, &p); pp[np++] = p;
        }
        lp_free(nx);
        int have_attested_claim = 0;
        for (int z = 0; z < fd->n && !have_attested_claim; z++) {
            const Cell *x = &fd->c[z];
            if (!x->hub && bit_count_and(&x->support, &st->open) &&
                (x->has_r || x->routes[R_CLAIM] > 0 || x->routes[R_SCAN] > 0 || x->routes[R_LAYER] > 0 || x->routes[R_DISCOURSE] > 0))
                have_attested_claim = 1;
        }
        for (int z = 0; z < fd->n; z++) {
            const Cell *x = &fd->c[z];
            if (!bit_count_and(&x->support, &st->open)) continue;
            int joint_obs = (x->segment || x->traj_votes >= 2) && bit_count_and(&x->support, &ss->content_mask) >= 2;
            if (have_attested_claim && !joint_obs && !x->has_r && !x->routes[R_CLAIM] && !x->routes[R_SCAN] && !x->routes[R_LAYER] && !x->routes[R_DISCOURSE])
                continue;
            if (!lp_program_is_realizable_answer_cell(st, hw, x)) continue;
            int already = 0;
            for (int k = 0; k < ss->nemit && !already; k++) already = lp_id_eq(&st->emitted.v[k], &x->id);
            if (already || lp_idmap_find(ss->skipped, &x->id) >= 0 || lp_idmap_find(proposed_ids, &x->id) >= 0) continue;
            Prop fp; memset(&fp, 0, sizeof fp); fp.id = x->id; fp.kind = P_CHAIN; fp.occ = -1; fp.shape = INFINITY;
            fp.path_cost = x->cost; fp.best_pos = x->best_pos;
            double raw_xc = x->has_r ? lp_confidence(&x->r, fw->k) : 0.0;
            fp.conf = (x->chain_conf > 0.0) ? x->chain_conf : raw_xc;
            lp_program_weigh_prop(st, fd, hw, &ss->content_mask, multi_anc_prompt, &fp);
            if (fp.grounds > 0) { lp_idmap_put(proposed_ids, &fp.id, NULL); pp[np++] = fp; }
        }
        lp_idmap_free(proposed_ids);
        int need_chain = (np == 0);
        if (ss->step == 0 && need_chain && fw->nalt > 0 && st->nocc > 0 && !envelope_hit(st)) {
            int *cand_occ = lp_alloc((size_t)st->nocc * sizeof *cand_occ);
            double *cand_sc = lp_alloc((size_t)st->nocc * sizeof *cand_sc);
            int ncand_occ = 0;
            for (int i = 0; i < st->nocc; i++) {
                if (!st->composed[i] || !bit_test(&st->open, i)) continue;
                int dup = 0;
                for (int k = 0; k < ncand_occ && !dup; k++) dup = lp_id_eq(&st->occ[cand_occ[k]], &st->occ[i]);
                if (!dup) {
                    cand_occ[ncand_occ] = i;
                    cand_sc[ncand_occ] = lp_cond_series(st->role[i] > 0.0 ? st->role[i] : fw->lambda,
                                                        st->salience[i] > 0.0 ? st->salience[i] : 1.0);
                    ncand_occ++;
                }
            }
            for (int a = 1; a < ncand_occ; a++) {
                int ci = cand_occ[a]; double cs = cand_sc[a]; int p = a;
                while (p > 0 && cand_sc[p - 1] < cs) { cand_occ[p] = cand_occ[p - 1]; cand_sc[p] = cand_sc[p - 1]; p--; }
                cand_occ[p] = ci; cand_sc[p] = cs;
            }
            for (int ci = 0; ci < ncand_occ && !envelope_hit(st); ci++) {
                int idx = cand_occ[ci];
                lp_id ans; ClaimStanding last;
                const lp_id *rd_id = (ss->bind[idx].choice >= 0) ? &fd->c[ss->bind[idx].choice].id : NULL;
                if (chain_from(st, &st->occ[idx], rd_id, &ans, &last)) {
                    if (!lp_program_is_realizable_id(st, hw, &ans)) continue;
                    int already = 0;
                    for (int k = 0; k < ss->nemit && !already; k++) already = lp_id_eq(&st->emitted.v[k], &ans);
                    already |= lp_idmap_find(ss->skipped, &ans) >= 0;
                    already |= lp_prompt_first(st, &ans) >= 0;
                    for (int k = 0; k < np && !already; k++) already = lp_id_eq(&pp[k].id, &ans);
                    if (already) continue;
                    Prop cp; memset(&cp, 0, sizeof cp); cp.id = ans; cp.kind = P_CHAIN; cp.occ = idx; cp.shape = INFINITY; cp.path_cost = INFINITY;
                    cp.chain_claim = last.claim;
                    cp.conf = lp_confidence(&last.r, fw->k); bit_set(st->pool, &cp.by[CH_STRAND], idx); cp.agree = 1;
                    cp.cont = 0;
                    cp.grounds = lp_owed(st, &cp.by[CH_STRAND], &st->open);
                    if (cp.grounds == 0) cp.grounds = (int)(st->role[idx] * 1000.0 + 0.5);
                    pp[np++] = cp;
                }
            }
            lp_free(cand_occ); lp_free(cand_sc);
        }
        if (ss->step == 0) {
            for (int z = 0; z < np; z++) {
                const double *d = lp_idmap_lookup(ss->distances, &pp[z].id);
                if (d) pp[z].shape = *d;
            }
        }
        if (ss->step > 0 && fw->nearest > 0 && !ss->step_in_memory_frontier && st->pass.n >= 2 && !envelope_hit(st)) {
            if (st->pass.n > INT_MAX) {
                lp_free(pp); st->work.truncated = 1;
                ss->disposition = "truncated: shape input exceeds indexed ordinal capacity";
                return 0;
            }
            int wn = (int)st->pass.n;
            const lp_id *win = st->pass.v;
            Curve *an = NULL;
            int na = shape_near(st, win, wn, NULL, NULL, 0, &an);
            lp_reserve((void **)&pp, &allocated, (size_t)np + (size_t)na, sizeof *pp);
            lp_idmap *indices = lp_idmap_new();
            for (int z = 0; z < np; z++) *lp_idmap_value(indices, lp_idmap_put(indices, &pp[z].id, NULL)) = (uint32_t)z;
            for (int c_ = 0; c_ < na; c_++) {
                int meet = -1;
                for (int k = an[c_].nv - 1; k >= 0 && meet < 0; k--)
                    for (int z = 0; z < wn; z++) if (lp_id_eq(&an[c_].v[k], &win[z])) { meet = k; break; }
                int nxt = -1;
                for (int k = meet + 1; meet >= 0 && k < an[c_].nv; k++)
                    if (lp_tier0_codepoint(T0, &an[c_].v[k]) < 0) { nxt = k; break; }
                if (nxt < 0) continue;
                const lp_id *id = &an[c_].v[nxt];
                if (!lp_program_is_realizable_id(st, hw, id)) continue;
                if (lp_idmap_find(ss->skipped, id) >= 0) continue;
                bool fresh;
                uint32_t *have = lp_idmap_get(indices, id, &fresh);
                if (!fresh) { if (an[c_].d < pp[*have].shape) pp[*have].shape = an[c_].d; continue; }
                *have = (uint32_t)np;
                Prop sp; memset(&sp, 0, sizeof sp); sp.id = *id; sp.kind = P_SHAPE; sp.occ = -1; sp.shape = an[c_].d; sp.path_cost = INFINITY;
                const Cell *x = cell_find(fd, id); if (x) { sp.conf = x->has_r ? lp_confidence(&x->r, fw->k) : 0.0; sp.path_cost = x->cost; sp.best_pos = x->best_pos; }
                lp_program_weigh_prop(st, fd, hw, &ss->content_mask, multi_anc_prompt, &sp); pp[np++] = sp;
            }
            for (int c_ = 0; c_ < na; c_++) free(an[c_].v);
            free(an); lp_idmap_free(indices);
        }

        {
            int has_attested_valid = 0;
            int has_anchor_attested_valid = 0;
            for (int z = 0; z < np; z++) {
                if (lp_verified_follow(&pp[z])) continue;
                const Cell *cx = cell_find(fd, &pp[z].id);
                Bits strand_sup = pp[z].by[CH_STRAND];
                if (cx && (cx->has_r || cx->routes[R_CLAIM] > 0 || cx->routes[R_LAYER] > 0 || cx->routes[R_SCAN] > 0 || cx->routes[R_DISCOURSE] > 0)) {
                    bit_union(st->pool, &strand_sup, &cx->support);
                }
                if (pp[z].conf <= 0.0) {
                    Bits sup_all = strand_sup;
                    for (int c_ = 0; c_ < 3; c_++)
                        bit_union(st->pool, &sup_all, &pp[z].by[c_]);
                    if (!bit_count_and(&sup_all, &ss->anchor_mask)) pp[z].grounds = 0;
                }
                if (pp[z].conf > 0.0 && pp[z].grounds > 0) {
                    has_attested_valid = 1;
                    if (bit_count_and(&strand_sup, &ss->anchor_mask) > 0)
                        has_anchor_attested_valid = 1;
                }
            }
            if (has_attested_valid) {
                int keep_n = 0;
                for (int z = 0; z < np; z++) {
                    if (lp_verified_follow(&pp[z])) { pp[keep_n++] = pp[z]; continue; }
                    const Cell *cx = cell_find(fd, &pp[z].id);
                    int joint_traj = cx && cx->traj_votes >= 2 && bit_count_and(&cx->direct_support, &ss->anchor_mask) >= 2;
                    if (pp[z].conf <= 0.0 && !joint_traj) continue;
                    if (has_anchor_attested_valid && !joint_traj) {
                        Bits strand_sup = pp[z].by[CH_STRAND];
                        if (cx && (cx->has_r || cx->routes[R_CLAIM] > 0 || cx->routes[R_LAYER] > 0 || cx->routes[R_SCAN] > 0 || cx->routes[R_DISCOURSE] > 0)) {
                            bit_union(st->pool, &strand_sup, &cx->support);
                        }
                        if (!bit_count_and(&strand_sup, &ss->anchor_mask)) continue;
                    }
                    pp[keep_n++] = pp[z];
                }
                np = keep_n;
            }
        }

        if (np) {
            int proposed = np;
            lp_program_receipt_watch(req, st, fd, "propose", ss->step + 1, NULL, 0, pp, np);
            if (ss->joint) np = lp_program_joint_proposals(st, fd, pp, np, ss->content_mask);
            if (ss->nemit) np = lp_program_continue_proposals(st, fd, pp, np, ss->content_mask, ss->ordered_first >= 0);
            np = terminal_standings(st, fd, pp, np);
            lp_program_receipt_watch(req, st, fd, "ground", ss->step + 1, NULL, 0, pp, np);
            if (req->receipt_out)
                fprintf(req->receipt_out, "{\"event\":\"grounding\",\"step\":%d,\"proposed\":%d,\"eligible\":%d}\n",
                        ss->step + 1, proposed, np);
            if (!np && !ss->nemit && !envelope_hit(st))
                ss->disposition = ss->no_joint;
        }
    }
    if (!np) {
        lp_free(pp);
        if (!ss->nemit && ss->nambig > 0 && fw->tie == FW_TIE_ASK && strncmp(ss->disposition, "abstained:", 10) != 0) {
            if (envelope_hit(st)) return 0;
            char *clarify = strdup(fw->ask_ambiguous);
            lp_program_append_out(&ss->out_buf, &ss->outn, clarify, 0, fw->combine_clauses);
            free(clarify);
            ss->disposition = "ambiguous: clarified with prompt";
        } else if (!ss->nemit && strncmp(ss->disposition, "abstained:", 10) != 0) {
            if (ss->ncentre || !strncmp(ss->disposition, "unresolved", 10))
                ss->disposition = "abstained: nothing follows and nothing grounds what is open";
        }
        return 0;
    }
    ss->pp = pp;
    ss->np = np;
    return 1;
}

