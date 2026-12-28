/* Concrete forward-pass stage implementations dispatched by internal_firmware.c:
 * ORIENT, ROUTE, SCAN, PROPOSE, STEER, SELECT, REALIZE, RECOUPLE, WITNESS. */
#include "program_stages.h"
#include "program_evidence.h"

#define turn_witness lp_program_turn_witness
#define receipt_step lp_program_receipt_step
#define receipt_witnessed lp_program_receipt_witnessed
#define receipt_unwitnessed lp_program_receipt_unwitnessed

/* Extract operand anchors (including negated non-operator operands, and excluding a clause-initial imperative framing VERB when >= 2 positive nominal anchors follow in coordination). */
static int build_operand_anchor_mask(const State *st, const lp_highway *hw, const Bits *within, double mean_r, Bits *out_mask, int *first_out, int *last_out){
    memset(out_mask, 0, sizeof *out_mask);
    int *idxs = lp_alloc((size_t)st->nocc * sizeof *idxs), n = 0;
    double max_r = 0.0;
    int has_neg = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i] || (st->polarity[i] < 0 && lp_is_negate_op_occ(st, i))) continue;
        if (within && !bit_test(within, i)) continue;
        if (!lp_is_anchor_occ(st, i, mean_r)) continue;
        idxs[n++] = i;
        if (st->polarity[i] < 0) has_neg = 1;
        if (st->role[i] > max_r) max_r = st->role[i];
    }
    if (n == 0) {
        double fallback_floor = mean_r > 0.0 ? mean_r : 0.0;
        for (int pass = 0; pass < 2 && n == 0; pass++) {
            double floor_w = pass == 0 ? fallback_floor : 0.0;
            for (int i = 0; i < st->nocc; i++) {
                if (!st->composed[i] || (st->polarity[i] < 0 && lp_is_negate_op_occ(st, i))) continue;
                if (!(st->role[i] > 0.0) || (pass == 0 && st->role[i] + 1e-12 < floor_w)) continue;
                if (within && !bit_test(within, i)) continue;
                idxs[n++] = i;
                if (st->polarity[i] < 0) has_neg = 1;
                if (st->role[i] > max_r) max_r = st->role[i];
            }
        }
    }
    int start = 0;
    if (!has_neg && n >= 3 && idxs[0] == 0 && st->role[0] + 1e-9 < max_r) {
        const lp_bank *upos_bk = hw ? lp_highway_bank(hw, "upos") : NULL;
        const lp_tier0_record *verb_rec = (upos_bk && upos_bk->list) ? lp_highway_at(hw, upos_bk->list, LP_UPOS_SLOT_VERB) : NULL;
        int occ0_verb = (verb_rec && lp_id_eq(&st->role_read[0], &verb_rec->id)) ||
                        (lp_id_eq(&st->role_read[0], &(lp_id){{0}}) && upos_bk && st->has_occ_mask[0] &&
                         lp_mask_has(st->occ_mask[0], upos_bk, LP_UPOS_SLOT_VERB));
        if (occ0_verb && lp_program_prompt_anchors_coordinated(st, hw, idxs[1], idxs[n - 1]))
            start = 1;
    }
    int cnt = 0, fa = -1, la = -1;
    for (int k = start; k < n; k++) {
        bit_set(st->pool, out_mask, idxs[k]);
        if (fa < 0) fa = idxs[k];
        la = idxs[k];
        cnt++;
    }
    lp_free(idxs);
    if (first_out) *first_out = fa;
    if (last_out) *last_out = la;
    return cnt;
}

/* Identify a shared anchor from separate witnessed path pairs. Never infer it
 * merely from word order, language, or the union of unrelated routes. */
static Bits shared_trajectory_anchors(const State *st, const Field *fd, const lp_highway *hw, Bits operands){
    Bits shared = {0};
    for (int i = 0; i < st->nocc; i++) {
        if (!bit_test(&operands, i)) continue;
        Bits peers = {0};
        for (int z = 0; z < fd->n; z++) {
            const Cell *x = &fd->c[z];
            const Bits *sup = &x->trajectory_support;
            if (x->traj_votes < 2 || !bit_test(sup, i) ||
                bit_count_and(sup, &operands) != 2 || !lp_program_is_realizable_answer_cell(st, hw, x)) continue;
            Bits selected = *sup;
            bit_intersect(st->pool, &selected, &operands);
            bit_union(st->pool, &peers, &selected);
        }
        int first = -1, last = -1;
        for (int j = 0; j < st->nocc; j++) {
            if (j == i || !bit_test(&peers, j)) continue;
            if (first < 0) first = j;
            last = j;
        }
        if (first >= 0 && last > first && lp_program_prompt_anchors_coordinated(st, hw, first, last))
            bit_set(st->pool, &shared, i);
    }
    return shared;
}

/* Check whether all remaining open operand anchors already have non-emitted, non-skipped, non-lateral attested answer cells in fd (Forward 20.12). */
int lp_open_anchors_covered_in_field(const State *st, const Field *fd, const lp_highway *hw, const Bits *open_ops,
                                         const lp_id *emitted, int nemit, const lp_idmap *skipped){
    int need = bit_count_and(open_ops, open_ops);
    if (need <= 0) return 0;
    Bits cov = { 0 };
    for (int z = 0; z < fd->n; z++) {
        const Cell *cx = &fd->c[z];
        if (!cx->has_r || cx->lateral_hop || !lp_program_is_realizable_answer_cell(st, hw, cx)) continue;
        int used = 0;
        for (int k = 0; k < nemit && !used; k++) used = lp_id_eq(&emitted[k], &cx->id);
        if (used || lp_idmap_find(skipped,&cx->id)>=0) continue;
        Bits selected = cx->direct_support;
        bit_intersect(st->pool, &selected, open_ops);
        bit_union(st->pool, &cov, &selected);
    }
    return bit_count_and(&cov, open_ops) >= need;
}

double lp_open_mass_covered_in_field(State *st, const Field *fd, const lp_highway *hw, const Bits *open_ops,
                                     const lp_id *emitted, int nemit, const lp_idmap *skipped){
    if (!bit_any(open_ops) || !lp_terminal_field(st,fd,open_ops)) return 0.0;
    Bits cov = { 0 };
    for (int z = 0; z < fd->n; z++) {
        const Cell *cx = &fd->c[z];
        if (!cx->has_r || cx->lateral_hop || !(cx->evidence_conf > 0.0) ||
            lp_id_eq(&cx->evidence, &(lp_id){{0}}) ||
            !lp_terminal_admitted(st,cx,cx->evidence) ||
            !lp_program_is_realizable_answer_cell(st, hw, cx)) continue;
        int used = 0;
        for (int k = 0; k < nemit && !used; k++) used = lp_id_eq(&emitted[k], &cx->id);
        if (used || lp_idmap_find(skipped, &cx->id) >= 0) continue;
        Bits selected = cx->evidence_support;
        bit_intersect(st->pool, &selected, &cx->direct_support);
        bit_intersect(st->pool, &selected, open_ops);
        bit_union(st->pool, &cov, &selected);
    }
    return lp_obligation_mass(st, &cov, open_ops);
}

void lp_stage_orient(PlanState *ps){
    State *st = ps->st;
    free(ps->R.cand); free(ps->R.first);
    ps->R = (Readings){0};
    ps->nambig = 0; ps->nbound = 0;
    if (ps->projection->active || envelope_hit(st)) {
        for (int i = 0; i < st->nocc; i++) ps->bind[i].choice = -1;
        ps->do_orient = 0;
        return;
    }
    ps->do_orient = 1;
    lp_program_readings_build(st, ps->fd, ps->bind, &ps->R);
    ps->nbound = lp_program_orient(st, ps->fd, ps->bind, &ps->R, &ps->nambig);
}

void lp_stage_route(PlanState *ps){
    State *st = ps->st;
    const Firmware *fw = st->fw;
    ps->ncentre = 0;
    ps->capped = 0;
    for (int i = 0; i < st->nocc; i++) {
        ps->capped |= ps->bind[i].capped;
        if (ps->bind[i].choice >= 0 && bit_test(&st->open, i)) {
            const Cell *reading = ps->fd->c + ps->bind[i].choice;
            /* An assigned value can answer the occurrence. Start a further
             * search from its actual origin unless it has a route of its own. */
            ps->centre[ps->ncentre++] = reading->onward == ROUTE_PROPERTY ? st->occ[i] : reading->id;
        }
    }
    free(ps->R.cand); free(ps->R.first);
    ps->R.cand = NULL; ps->R.first = NULL;

    /* A structural posting overflow says nothing about the claim
     * adjacency. Only an unresolved identity lacks a search origin. */
    if (!ps->ncentre) {
        for (int i = 0; i < st->nocc; i++) {
            if (bit_test(&st->open, i) && !st->oov_occ[i] && lp_is_anchor_occ(st, i, ps->mean_role))
                ps->centre[ps->ncentre++] = st->occ[i];
        }
        if (!ps->ncentre) {
            for (int i = 0; i < st->nocc; i++) {
                if (bit_test(&st->open, i) && !st->oov_occ[i] && st->role[i] > 0.0)
                    ps->centre[ps->ncentre++] = st->occ[i];
            }
        }
    }
    if (st->trace_out)
        fprintf(st->trace_out, "ROUTE      hops %d, fan %d, k %g, lambda %g, emit at most %d, from %d centre%s\n",
                fw->hops, fw->fan, fw->k, fw->lambda, ps->max_emit_eff, ps->ncentre, ps->ncentre == 1 ? "" : "s");

    int init_fa = -1, init_la = -1;
    int n_init_operands = build_operand_anchor_mask(st, ps->hw, &st->open, ps->mean_role, &ps->init_operand_mask, &init_fa, &init_la);
    int has_neg_operand = 0;
    for (int i = 0; i < st->nocc && !has_neg_operand; i++)
        if (bit_test(&ps->init_operand_mask, i) && st->polarity[i] < 0) has_neg_operand = 1;
    ps->prompt_was_coordinated = (!has_neg_operand && n_init_operands >= 2) ? lp_program_prompt_anchors_coordinated(st, ps->hw, init_fa, init_la) : 0;
    if (ps->prompt_was_coordinated && fw->combine_clauses && n_init_operands > 2) {
        ps->shared = shared_trajectory_anchors(st, ps->fd, ps->hw, ps->init_operand_mask);
        if (bit_count_and(&ps->shared, &ps->shared) != 1) ps->shared = (Bits){0};
        bit_clear(st->pool, &ps->init_operand_mask, &ps->shared);
    }

    ps->t_sc0 = now();
    ps->fd_before_scan = ps->fd->n;
    ps->need_scan = !ps->plan->impossible;
    if (!ps->plan->impossible && !ps->ungrounded_oov && n_init_operands > 0) {
        int coord_sc = (n_init_operands >= 2) ? ps->prompt_was_coordinated : 1;
        if (!coord_sc) {
            int has_joint = 0, existing_evidence = 0;
            for (int z = 0; z < ps->fd->n && !has_joint; z++) {
                const Cell *cx = &ps->fd->c[z];
                if (cx->evidence_conf > 0.0 && bit_count_and(&cx->evidence_support, &ps->init_operand_mask) == n_init_operands)
                    existing_evidence = 1;
                if (!cx->has_r || cx->lateral_hop || !lp_program_is_realizable_answer_cell(st, ps->hw, cx)) continue;
                if (!(cx->evidence_conf > 0.0)) continue;
                Bits jsup = cx->direct_support;
                bit_intersect(st->pool, &jsup, &cx->evidence_support);
                if (bit_count_and(&jsup, &ps->init_operand_mask) == n_init_operands) has_joint = 1;
            }
            if (has_joint) ps->need_scan = 0;
            else if (!ps->projection->active && !existing_evidence && ps->ncentre > 0 &&
                     ps->scan_coverage < n_init_operands && !envelope_hit(st)) {
                if (ps->early_first < 0) ps->early_first = lp_program_joint_first(st, ps->init_operand_mask, NULL, NULL, NULL);
                if (ps->early_first >= 0 && ps->early_first < st->ntraj - 1 && st->ntraj == st->nocc) {
                    if (ps->plan->first < 0 && !ps->early_next && !ps->early_checked) {
                        ps->early_count = follows(st, &ps->early_next, ps->early_first);
                        ps->early_checked = 1;
                    }
                    /* Do NOT disable A* SCAN simply because the exact prompt sequence
                     * never appeared verbatim in a stored trajectory (`early_count == 0`):
                     * multi-hop relational/highway queries must still traverse rated claims
                     * and tier0.highway crosswalks under SCAN's per-hop hub filter. */
                    if (ps->req->receipt_out && !envelope_hit(st))
                        fprintf(ps->req->receipt_out, "{\"event\":\"scan_plan\",\"claim_coverage_bound\":%d,\"required\":%d,\"successors\":%d,\"scan\":%s}\n",
                                ps->scan_coverage, n_init_operands, ps->early_count, ps->need_scan ? "true" : "false");
                } else ps->early_first = -1;
            }
        } else {
            if (lp_open_anchors_covered_in_field(st, ps->fd, ps->hw, &ps->init_operand_mask, NULL, 0, ps->skipped))
                ps->need_scan = 0;
        }
    }
}

int lp_stage_scan_reachable(const PlanState *ps){
    return !ps->projection->active && !ps->ungrounded_oov && ps->need_scan && !envelope_hit(ps->st) && ps->ncentre > 0;
}

void lp_stage_scan(PlanState *ps){
    lp_program_scan(ps->st, ps->fd, ps->centre, ps->ncentre, &ps->init_operand_mask, ps->prompt_was_coordinated);
    if (ps->fd->n > ps->fd_before_scan) lp_spectral_field_build(ps->st, ps->fd);
}

