/* Deficit-driven middleware stack over the forward-pass Working State.
 *
 * Models forward planning like a conditional, re-entrant middleware pipeline:
 *   1. Inspect the shared Working Context (State + Field + PlanState) to compute
 *      5 continuous structural deficits in [0, 1] AND their exact occurrence slices.
 *   2. Evaluate each registered middleware stage (RELAX, INTERSECT, EXTEND,
 *      DISCRIMINATE, EMIT) against the deficits modulated by firmware weights.
 *   3. Funnel ONLY the relevant occurrence slice (LpStageSlice) into the winning
 *      middleware stage, re-orient on state changes, and loop until EMIT outranks
 *      every operator or deterministic step capacity is exhausted.
 *   4. On multi-step emission, RECOUPLE re-enters the exact same middleware stack
 *      via lp_program_planner_reenter() with the remaining open-obligation slice.
 *
 * Zero hardcoded dataset names, relation names, language checks, or wall-clock branches. */
#include "program_stages.h"
#include "program_evidence.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    double uncovered;
    double disconnected;
    double entropy;
    double dead_end;
    double low_mass;
    int    has_unexpanded_lexical;
    int    n_anchors;
    size_t readings;
    Bits   anchor_occ;
    Bits   uncovered_occ;
    Bits   disconnected_occ;
    Bits   ambig_occ;
    Bits   dead_end_occ;
} PlannerDeficits;

enum {
    PLAN_OP_EMIT = 0,
    PLAN_OP_INTERSECT,
    PLAN_OP_DISCRIMINATE,
    PLAN_OP_EXTEND,
    PLAN_OP_RELAX,
    PLAN_OP_COUNT
};

typedef struct {
    PlanState *ps;
    double t_layers, t_walk, t_ctx, t_scan;
    int ran_expand, ran_walk, ran_ctx, ran_spec, ran_scan;
    int dirty_orient;
} MiddlewareRun;

typedef struct {
    int op;
    const char *name;
    int    (*can_run)(const PlanState *ps, const PlannerDeficits *d);
    double (*score)(const PlanState *ps, const PlannerDeficits *d);
    Bits   (*slice_of)(const PlanState *ps, const PlannerDeficits *d);
    void   (*invoke)(MiddlewareRun *run, const PlannerDeficits *d, const LpStageSlice *slice);
} LpMiddlewareStage;

static double anchor_mask_mass(const State *st, const Bits *set, const Bits *anc){
    double m = 0.0;
    for (int i = 0; i < st->nocc; i++) {
        if (!bit_test(anc, i) || !bit_test(set, i)) continue;
        double w = (st->salience && st->salience[i] > 0.0) ? st->salience[i]
                 : (st->role[i] > 0.0 ? st->role[i] : 1.0);
        m += w;
    }
    return m;
}

static void slice_occ_bounds(const State *st, const Bits *slice, int *from_out, int *to_out){
    int lo = -1, hi = -1;
    if (slice && bit_any(slice)) {
        for (int i = 0; i < st->nocc; i++) {
            if (!bit_test(slice, i)) continue;
            if (lo < 0) lo = i;
            hi = i + 1;
        }
    }
    if (lo < 0) { lo = 0; hi = st->nocc; }
    *from_out = lo;
    *to_out = hi;
}

static PlannerDeficits measure_deficits(const PlanState *ps, int disc_ran, int expanded_layers){
    PlannerDeficits d = {0};
    State *st = ps->st;
    const Field *fd = ps->fd;
    const lp_highway *hw = ps->hw;
    const Firmware *fw = st->fw;

    /* Intersect init_operand_mask with st->open so re-entry after RECOUPLE measures
     * deficits strictly on remaining open obligations rather than discharged ones. */
    Bits anc = ps->init_operand_mask;
    if (bit_any(&anc)) bit_intersect(st->pool, &anc, &st->open);
    if (!bit_any(&anc)) {
        for (int i = 0; i < st->nocc; i++) {
            if (st->composed[i] && bit_test(&st->open, i) &&
                !(st->polarity[i] < 0 && lp_is_negate_op_occ(st, i)) &&
                !lp_occ_is_interrogative_head(st, i) && st->role[i] > 0.0)
                bit_set(st->pool, &anc, i);
        }
    }
    d.anchor_occ = anc;
    d.n_anchors = bit_count_and(&anc, &anc);
    double total_mass = anchor_mask_mass(st, &anc, &anc);
    if (d.n_anchors <= 0 || !(total_mass > 0.0)) return d;

    Bits neg_anc = {0};
    for (int i = 0; i < st->nocc; i++) {
        if (bit_test(&anc, i) && st->polarity[i] < 0) bit_set(st->pool, &neg_anc, i);
    }

    Bits cov_any = {0};
    Bits cov_real = {0};
    Bits unexp_lex_occ = {0};
    double best_joint_mass = 0.0;
    double best_real_conf = 0.0;
    int ordered_joint=0;
    double best_any_trust = 0.0;

    /* Track distinct competing concept/reading clusters (not parallel properties of
     * the same concept) so Shannon entropy reflects true sense ambiguity. */
    typedef struct { double strength; int cell; } Reading;

    /* Batch-prefetch candidate paths once before checking lexical-tuple arity
     * so measure_deficits never issues 1-by-1 reader_parts DB round-trips. */
    if (st->rd && fd->n > 0) {
        Ids need_pre = {0};
        for (int z = 0; z < fd->n; z++) {
            const Cell *x = &fd->c[z];
            if ((x->has_r || lp_ordered_evidence(x,x->evidence)) && !x->lateral_hop && x->evidence_conf > 0.0 &&
                lp_program_is_realizable_answer_cell(st, hw, x) &&
                bit_count_and(&x->direct_support, &anc) > 0)
                lp_push(&need_pre, x->id);
        }
        if (need_pre.n > 0) {
            uint64_t r0 = reader_trips(st->rd);
            reader_prefetch_direct(st->rd, need_pre.v, need_pre.n);
            uint64_t rt = reader_trips(st->rd) - r0;
            st->trips += rt;
            st->work.db_probes += rt;
        }
        lp_vec_free(&need_pre);
    }

    if (!lp_terminal_field(st, fd, &anc)) return d;
    int multi_joint = (d.n_anchors >= 2 && !ps->prompt_was_coordinated);
    lp_idmap *readings = lp_idmap_sized(sizeof(Reading));

    for (int z = 0; z < fd->n; z++) {
        const Cell *x = &fd->c[z];
        int is_lex_origin = (x->layer == 0 && !x->lateral_hop && !x->hub &&
                             x->onward != ROUTE_PROPERTY && x->lexical_conf > 0.0 &&
                             bit_count_and(&x->lexical_support, &anc) > 0);
        if (is_lex_origin) {
            d.has_unexpanded_lexical = 1;
            Bits lsup = x->lexical_support;
            bit_intersect(st->pool, &lsup, &anc);
            bit_union(st->pool, &cov_any, &lsup);
            bit_union(st->pool, &unexp_lex_occ, &lsup);
        }
        if (bit_any(&neg_anc) && x->layer == 0 && !x->lateral_hop && !x->hub &&
            bit_count_and(&x->neg_support, &neg_anc) > 0) {
            d.has_unexpanded_lexical = 1;
            Bits nsup = x->neg_support;
            bit_intersect(st->pool, &nsup, &neg_anc);
            bit_union(st->pool, &cov_any, &nsup);
            bit_union(st->pool, &unexp_lex_occ, &nsup);
        }

        int has_pos = (x->has_r && x->evidence_conf > 0.0) || (x->force > 0.0 && bit_count_and(&x->direct_support, &anc) > 0);
        if (has_pos && !x->lateral_hop) {
            Bits sup = x->direct_support;
            bit_intersect(st->pool, &sup, &anc);
            bit_union(st->pool, &cov_any, &sup);
        }

        if ((x->has_r || lp_ordered_evidence(x,x->evidence)) && !x->lateral_hop && x->evidence_conf > 0.0 &&
            lp_program_is_realizable_answer_cell(st, hw, x) &&
            (!bit_any(&neg_anc) || !bit_count_and(&x->neg_support, &neg_anc))) {
            Bits rsup = x->direct_support;
            bit_intersect(st->pool, &rsup, &x->evidence_support);
            bit_intersect(st->pool, &rsup, &anc);
            if (bit_any(&rsup) && !lp_program_is_lexical_tuple_id(st, hw, &x->id)) {
                double conf_floor = lp_clamp01(fw->confidence_floor);
                double cell_trust = lp_terminal_trust(st, x, x->evidence);
                double trust_scale = (conf_floor > 0.0 && cell_trust < conf_floor)
                    ? lp_clamp01(cell_trust / conf_floor) : 1.0;
                double jm = anchor_mask_mass(st, &rsup, &anc) * trust_scale;
                if (jm > best_joint_mass) best_joint_mass = jm;
                if (cell_trust > best_any_trust) best_any_trust = cell_trust;
                int eligible_cov = (!multi_joint || bit_count_and(&rsup, &anc) >= d.n_anchors) &&
                                   lp_terminal_admitted(st, x, x->evidence);
                if (eligible_cov) {
                    bit_union(st->pool, &cov_real, &rsup);
                    if (multi_joint && lp_ordered_evidence(x,x->evidence) &&
                        bit_count_and(&x->trajectory_support,&anc)==d.n_anchors) ordered_joint=1;
                    if (cell_trust > best_real_conf) best_real_conf = cell_trust;
                    double strength = x->evidence_conf * (0.5 + 0.5 * lp_clamp01(x->force));
                    if (strength > 0.0) {
                        lp_id cid = !lp_id_eq(&x->lexical_concept, &(lp_id){{0}}) ? x->lexical_concept
                                  : (!lp_id_eq(&x->origin_sense, &(lp_id){{0}}) ? x->origin_sense : x->via);
                        if (lp_id_eq(&cid, &(lp_id){{0}})) cid = x->id;
                        bool fresh;
                        Reading *best = lp_idmap_get(readings, &cid, &fresh);
                        if (fresh || strength > best->strength ||
                            (strength == best->strength && lp_id_cmp(&x->id,&fd->c[best->cell].id)<0))
                            *best = (Reading){strength,z};
                    }
                }
            }
        }
    }

    double cov_mass = anchor_mask_mass(st, &cov_any, &anc);
    double real_mass = anchor_mask_mass(st, &cov_real, &anc);

    /* 1. Uncovered anchors: open anchor mass with zero positive grounding. */
    d.uncovered_occ = anc;
    bit_clear(st->pool, &d.uncovered_occ, &cov_any);
    d.uncovered = lp_clamp01(1.0 - cov_mass / total_mass);

    /* 2. Disconnected components: multi-anchor uncoordinated prompts sitting in separate islands. */
    if (d.n_anchors >= 2 && !ps->prompt_was_coordinated) {
        double raw_disc = lp_clamp01(1.0 - best_joint_mass / total_mass);
        d.disconnected = lp_clamp01(raw_disc * (1.0 - d.uncovered));
        if (d.disconnected > 0.0) d.disconnected_occ = anc;
    }

    /* 3. High entropy / ambiguity: unresolved reading ties on active anchors plus close
     *    competing sense clusters (modulated down once ORIENT resolves a clear reading). */
    int resolved_clean = 0;
    double ambig_mass = 0.0;
    for (int i = 0; i < st->nocc; i++) {
        if (!bit_test(&anc, i)) continue;
        if (ps->bind[i].choice >= 0 && ps->bind[i].level == 0)
            resolved_clean++;
        else if (ps->bind[i].choice >= 0 && ps->bind[i].level > 0) {
            double w = (st->salience && st->salience[i] > 0.0) ? st->salience[i]
                     : (st->role[i] > 0.0 ? st->role[i] : 1.0);
            ambig_mass += w;
            bit_set(st->pool, &d.ambig_occ, i);
        }
    }
    double ambig_frac = lp_clamp01(ambig_mass / total_mass);
    double h_norm = 0.0;
    d.readings = lp_idmap_count(readings);
    if (d.readings >= 2) {
        /* Every eligible reading contributes once. Inverse perplexity
         * changes continuously even when a very weak reading appears. */
        lp_id *order = lp_alloc(d.readings*sizeof *order);
        memcpy(order,lp_idmap_keys(readings),d.readings*sizeof *order);
        lp_sort(order,d.readings,sizeof *order,lp_id_cmp);
        double sum=0.0;
        for (size_t i=0;i<d.readings;i++)
            sum+=((Reading *)lp_idmap_lookup(readings,order+i))->strength;
        typedef struct { double pos,neg; } Split;
        Split *splits=st->spectral.ready && st->spectral.fiedler_mode>=0 ?
            lp_zalloc(lp_idmap_count(st->spectral.idx_of)*sizeof *splits) : NULL;
        double h=0.0, separated=0.0;
        for (size_t i=0;i<d.readings;i++) {
            const Reading *r=lp_idmap_lookup(readings,order+i);
            double p=r->strength/sum;
            if (!(p>0.0)) continue;
            h-=p*log(p);
            if (!st->spectral.ready || st->spectral.fiedler_mode<0) continue;
            int64_t ix=lp_idmap_find(st->spectral.idx_of,&fd->c[r->cell].id);
            if (ix<0) continue;
            uint64_t group=*lp_idmap_value(st->spectral.idx_of,(size_t)ix);
            Split *part=splits+group;
            double y=st->spectral.Y[(size_t)ix*(size_t)st->spectral.k+(size_t)st->spectral.fiedler_mode];
            if (y>0) { separated+=p*part->neg; part->pos+=p; }
            if (y<0) { separated+=p*part->pos; part->neg+=p; }
        }
        lp_free(splits);
        lp_free(order);
        h_norm=lp_cond_parallel(lp_clamp01(1.0-exp(-h)),lp_clamp01(2.0*separated));
        if (resolved_clean >= d.n_anchors && ambig_mass <= 0.0) h_norm *= 0.25;
        else if (disc_ran) h_norm *= 0.5;
        if (!bit_any(&d.ambig_occ) && h_norm > 0.0) d.ambig_occ = anc;
    }
    lp_idmap_free(readings);
    d.entropy = lp_clamp01(h_norm > ambig_frac ? h_norm : ambig_frac);

    /* 4. No continuation / dead end: covered anchors lacking realizable answer or
     *    carrying unexpanded layer-0 lexical concept origins awaiting definition projection. */
    d.dead_end_occ = cov_any;
    bit_clear(st->pool, &d.dead_end_occ, &cov_real);
    if (d.has_unexpanded_lexical && !expanded_layers && !ordered_joint)
        bit_union(st->pool, &d.dead_end_occ, &unexp_lex_occ);
    if (cov_mass > 0.0) {
        d.dead_end = lp_clamp01(1.0 - real_mass / cov_mass);
        if (d.has_unexpanded_lexical && !expanded_layers && !ordered_joint)
            d.dead_end = lp_cond_parallel(d.dead_end, 0.80);
    }

    /* Attenuate entropy by (1 - uncovered) * (1 - dead_end): expand unexpanded
     * concept origins and cover missing anchors before discriminating incomplete sets. */
    d.entropy = lp_clamp01(d.entropy * (1.0 - d.uncovered) * (1.0 - d.dead_end));

    /* 5. Insufficient mass / trust: calibrated against user-firmware confidence_floor
     *    (orthogonal to multi-anchor disconnectedness and hop tax). */
    double conf_floor = lp_clamp01(fw->confidence_floor);
    double trust_mass = best_real_conf > best_any_trust ? best_real_conf : best_any_trust;
    if (cov_mass <= 0.0 && real_mass <= 0.0) d.low_mass = 1.0;
    else if (conf_floor > 0.0) d.low_mass = lp_clamp01(1.0 - trust_mass / conf_floor);
    else d.low_mass = trust_mass > 0.0 ? 0.0 : 1.0;

    return d;
}

static int run_one_layer_round(MiddlewareRun *run, const Bits *target_occ){
    PlanState *ps = run->ps;
    State *st = ps->st;
    if (ps->layer_round_next >= st->fw->rounds || envelope_hit(st)) return 0;
    double t = now();
    lp_idmap *heads = lp_idmap_sized(sizeof(HeadStat));
    int fresh = lp_program_layer_round_sliced(st, ps->fd, ps->layer_round_next, heads, target_occ);
    lp_program_receipt_watch(ps->req, st, ps->fd, "layer", ps->layer_round_next, NULL, 0, NULL, 0);
    if (st->trace_out) heads_say(st, heads, "heads");
    lp_idmap_free(heads);
    run->t_layers += now() - t;
    ps->layer_round_next++;
    if (!fresh) ps->layer_round_next = st->fw->rounds;
    return fresh;
}

/* ---- Registered middleware handlers (condition, score, slice, invoke) ---- */

static int mw_emit_can(const PlanState *ps, const PlannerDeficits *d){ (void)ps; (void)d; return 1; }
static double mw_emit_score(const PlanState *ps, const PlannerDeficits *d){
    double max_def = d->uncovered;
    if (d->disconnected > max_def) max_def = d->disconnected;
    if (d->entropy > max_def) max_def = d->entropy;
    if (d->dead_end > max_def) max_def = d->dead_end;
    if (d->low_mass > max_def) max_def = d->low_mass;
    double ef = lp_clamp01(ps->st->fw->planner_emit_floor);
    return ef + (1.0 - max_def) * (1.0 - ef);
}
static Bits mw_emit_slice(const PlanState *ps, const PlannerDeficits *d){ (void)ps; return d->anchor_occ; }
static void mw_emit_invoke(MiddlewareRun *run, const PlannerDeficits *d, const LpStageSlice *slice){
    (void)run; (void)d; (void)slice;
}

static int mw_relax_can(const PlanState *ps, const PlannerDeficits *d){
    return !ps->relax_done && ps->st->fw->nearest != 0 &&
           (d->uncovered > 0.0 || d->low_mass > 0.0 ||
            (d->dead_end > 0.0 && d->n_anchors <= 1 && ps->layer_round_next >= ps->st->fw->rounds && ps->scan_done));
}
static double mw_relax_score(const PlanState *ps, const PlannerDeficits *d){
    return ps->st->fw->planner_w_relax * (0.55 * d->uncovered + 0.25 * d->low_mass + 0.20 * d->dead_end);
}
static Bits mw_relax_slice(const PlanState *ps, const PlannerDeficits *d){
    (void)ps;
    if (bit_any(&d->uncovered_occ)) return d->uncovered_occ;
    if (bit_any(&d->dead_end_occ)) return d->dead_end_occ;
    return d->anchor_occ;
}
static void mw_relax_invoke(MiddlewareRun *run, const PlannerDeficits *d, const LpStageSlice *slice){
    (void)d;
    PlanState *ps = run->ps;
    int before_fd = ps->fd->n;
    ps->relax_done = 1;
    if (lp_program_shape_relax(ps->st, ps->fd, ps->distances, &slice->target_occ,
                               ps->form_rows, ps->nform_rows) > 0 || ps->fd->n > before_fd)
        run->dirty_orient = 1;
}

static int mw_intersect_can(const PlanState *ps, const PlannerDeficits *d){
    return (d->disconnected > 0.0 || d->dead_end > 0.0 || d->uncovered > 0.0) &&
           ((ps->layer_round_next < ps->st->fw->rounds) || (!ps->scan_done && lp_stage_scan_reachable(ps)));
}
static double mw_intersect_score(const PlanState *ps, const PlannerDeficits *d){
    return ps->st->fw->planner_w_intersect * (0.65 * d->disconnected + 0.25 * d->dead_end + 0.10 * d->uncovered);
}
static Bits mw_intersect_slice(const PlanState *ps, const PlannerDeficits *d){
    (void)ps; return bit_any(&d->disconnected_occ) ? d->disconnected_occ : d->anchor_occ;
}
static int ordered_input(MiddlewareRun *run, const PlannerDeficits *d, const LpStageSlice *slice){
    PlanState *ps=run->ps;
    /* One intersection of the actual input postings can already connect
     * the open islands. Let the ordinary deficits evaluate its evidence
     * before expanding to new layers. Only an admitted reading with two
     * distinct witnessed paths can contribute joint coverage. */
    if (!ps->ordered_checked && !ps->reentry_count && d->disconnected>0.0 &&
        !d->readings && !bit_any(&d->uncovered_occ) && !ps->st->witness_scoped &&
        ps->input_keys && ps->nform_rows && bit_equal(&slice->target_occ,&d->anchor_occ)) {
        ps->ordered_checked=1;
        if (lp_program_couple_dag_context(ps->st,ps->fd,ps->input_keys,ps->input_hubs,
                                          ps->form_rows,ps->nform_rows,ps->req)>0) {
            run->dirty_orient=1;
            return 1;
        }
        if (envelope_hit(ps->st)) return 1;
    }
    return 0;
}

static void mw_intersect_invoke(MiddlewareRun *run, const PlannerDeficits *d, const LpStageSlice *slice){
    PlanState *ps = run->ps;
    int before_fd = ps->fd->n;
    if (ordered_input(run,d,slice)) return;
    if (ps->layer_round_next < ps->st->fw->rounds) {
        run->ran_expand = 1;
        int fresh = run_one_layer_round(run, &slice->target_occ);
        if (fresh || ps->fd->n > before_fd) run->dirty_orient = 1;
    } else if (!ps->scan_done && lp_stage_scan_reachable(ps)) {
        double ts = now();
        ps->scan_done = 1; run->ran_scan = 1;
        lp_stage_scan(ps);
        if (ps->st->spectral.ready) { ps->spec_done = 1; run->ran_spec = 1; }
        run->t_scan += now() - ts;
        if (ps->fd->n > before_fd) run->dirty_orient = 1;
    }
}

static int mw_extend_can(const PlanState *ps, const PlannerDeficits *d){
    const Firmware *fw = ps->st->fw;
    int can_walk_ctx = (d->disconnected <= 0.0) &&
                       ((!ps->walk_done && fw->walks > 0 && fw->steps > 0) || !ps->ctx_done);
    return (d->dead_end > 0.0 || d->low_mass > 0.0 || d->disconnected > 0.0) &&
           ((ps->layer_round_next < fw->rounds) ||
            can_walk_ctx ||
            (!ps->scan_done && lp_stage_scan_reachable(ps)));
}
static double mw_extend_score(const PlanState *ps, const PlannerDeficits *d){
    return ps->st->fw->planner_w_extend * (0.65 * d->dead_end + 0.25 * d->low_mass + 0.10 * d->disconnected);
}
static Bits mw_extend_slice(const PlanState *ps, const PlannerDeficits *d){
    (void)ps; return bit_any(&d->dead_end_occ) ? d->dead_end_occ : d->anchor_occ;
}
static void mw_extend_invoke(MiddlewareRun *run, const PlannerDeficits *d, const LpStageSlice *slice){
    PlanState *ps = run->ps;
    State *st = ps->st;
    const Firmware *fw = st->fw;
    int before_fd = ps->fd->n;
    if (ordered_input(run,d,slice)) return;
    if (ps->layer_round_next < fw->rounds) {
        run->ran_expand = 1;
        int fresh = run_one_layer_round(run, &slice->target_occ);
        if (fresh || ps->fd->n > before_fd) run->dirty_orient = 1;
    } else if (d->disconnected <= 0.0 && ((!ps->walk_done && fw->walks > 0 && fw->steps > 0) || !ps->ctx_done)) {
        int lo = 0, hi = st->nocc;
        slice_occ_bounds(st, &slice->target_occ, &lo, &hi);
        if (!ps->walk_done && fw->walks > 0 && fw->steps > 0) {
            double tw = now();
            lp_program_walk(st, lo, hi);
            run->t_walk += now() - tw;
            ps->walk_done = 1; run->ran_walk = 1;
        }
        if (!ps->ctx_done && !envelope_hit(st)) {
            double tc = now();
            context(st, lo, hi);
            run->t_ctx += now() - tc;
            ps->ctx_done = 1; run->ran_ctx = 1;
        }
        run->dirty_orient = 1;
    } else if (!ps->scan_done && lp_stage_scan_reachable(ps)) {
        double ts = now();
        ps->scan_done = 1; run->ran_scan = 1;
        lp_stage_scan(ps);
        if (st->spectral.ready) { ps->spec_done = 1; run->ran_spec = 1; }
        run->t_scan += now() - ts;
        if (ps->fd->n > before_fd) run->dirty_orient = 1;
    }
}

static int mw_disc_can(const PlanState *ps, const PlannerDeficits *d){
    const Firmware *fw = ps->st->fw;
    if (!(d->entropy > 0.0)) return 0;
    if (!ps->spec_done) return 1;
    /* Random walks / context co-occurrence disambiguate across multiple anchors
     * or when firmware requires resolving ambiguity before asking (tie == ask).
     * Walking outward from a lone anchor under tie != ask has no second anchor
     * to intersect and only inflates probe/row budget. */
    if (!ps->disc_done && (d->n_anchors >= 2 || fw->tie == FW_TIE_ASK) &&
        ((!ps->walk_done && fw->walks > 0 && fw->steps > 0) || !ps->ctx_done))
        return 1;
    return 0;
}
static double mw_disc_score(const PlanState *ps, const PlannerDeficits *d){
    return ps->st->fw->planner_w_discriminate * (0.75 * d->entropy + 0.15 * d->disconnected + 0.10 * d->low_mass);
}
static Bits mw_disc_slice(const PlanState *ps, const PlannerDeficits *d){
    (void)ps; return bit_any(&d->ambig_occ) ? d->ambig_occ : d->anchor_occ;
}
static void mw_disc_invoke(MiddlewareRun *run, const PlannerDeficits *d, const LpStageSlice *slice){
    (void)d;
    PlanState *ps = run->ps;
    State *st = ps->st;
    const Firmware *fw = st->fw;
    if (!ps->spec_done) {
        lp_spectral_field_build(st, ps->fd);
        ps->spec_done = 1; run->ran_spec = 1;
        run->dirty_orient = 1;
    } else {
        int lo = 0, hi = st->nocc;
        slice_occ_bounds(st, &slice->target_occ, &lo, &hi);
        ps->disc_done = 1;
        if (!ps->walk_done && fw->walks > 0 && fw->steps > 0) {
            double tw = now();
            lp_program_walk(st, lo, hi);
            run->t_walk += now() - tw;
            ps->walk_done = 1; run->ran_walk = 1;
        }
        if (!ps->ctx_done && !envelope_hit(st)) {
            double tc = now();
            context(st, lo, hi);
            run->t_ctx += now() - tc;
            ps->ctx_done = 1; run->ran_ctx = 1;
        }
        lp_spectral_field_build(st, ps->fd);
        run->dirty_orient = 1;
    }
}

/* Deterministic tie-breaking order: EMIT > INTERSECT > DISCRIMINATE > EXTEND > RELAX */
static const LpMiddlewareStage MIDDLEWARE[PLAN_OP_COUNT] = {
    [PLAN_OP_EMIT]         = { PLAN_OP_EMIT,         "EMIT",         mw_emit_can,      mw_emit_score,      mw_emit_slice,      mw_emit_invoke      },
    [PLAN_OP_INTERSECT]    = { PLAN_OP_INTERSECT,    "INTERSECT",    mw_intersect_can, mw_intersect_score, mw_intersect_slice, mw_intersect_invoke },
    [PLAN_OP_DISCRIMINATE] = { PLAN_OP_DISCRIMINATE, "DISCRIMINATE", mw_disc_can,      mw_disc_score,      mw_disc_slice,      mw_disc_invoke      },
    [PLAN_OP_EXTEND]       = { PLAN_OP_EXTEND,       "EXTEND",       mw_extend_can,    mw_extend_score,    mw_extend_slice,    mw_extend_invoke    },
    [PLAN_OP_RELAX]        = { PLAN_OP_RELAX,        "RELAX",        mw_relax_can,     mw_relax_score,     mw_relax_slice,     mw_relax_invoke     },
};

static void emit_planner_receipt(const PlanState *ps, int step, int reentry, const PlannerDeficits *d,
                                 const double scores[PLAN_OP_COUNT], const LpStageSlice *slice){
    const State *st = ps->st;
    if (ps->req->receipt_out) {
        fprintf(ps->req->receipt_out,
                "{\"event\":\"planner_step\",\"step\":%d,\"reentry\":%d,"
                "\"readings\":%zu,\"deficits\":{\"uncovered\":%.3f,\"disconnected\":%.3f,\"entropy\":%.3f,\"dead_end\":%.3f,\"low_mass\":%.3f},"
                "\"scores\":{\"relax\":%.3f,\"intersect\":%.3f,\"extend\":%.3f,\"discriminate\":%.3f,\"emit\":%.3f},"
                "\"slice\":[",
                step, reentry, d->readings,
                d->uncovered, d->disconnected, d->entropy, d->dead_end, d->low_mass,
                scores[PLAN_OP_RELAX], scores[PLAN_OP_INTERSECT], scores[PLAN_OP_EXTEND],
                scores[PLAN_OP_DISCRIMINATE], scores[PLAN_OP_EMIT]);
        int comma = 0;
        for (int i = 0; i < st->nocc; i++) {
            if (bit_test(&slice->target_occ, i))
                fprintf(ps->req->receipt_out, "%s%d", comma++ ? "," : "", i);
        }
        fprintf(ps->req->receipt_out, "],\"chosen\":\"%s\"}\n", MIDDLEWARE[slice->op].name);
    }
    if (st->trace_out) {
        fprintf(st->trace_out,
                "PLANNER    step %d%s  def(u=%.2f d=%.2f e=%.2f de=%.2f lm=%.2f) -> %s (%.3f)\n",
                step, reentry ? " [reenter]" : "",
                d->uncovered, d->disconnected, d->entropy, d->dead_end, d->low_mass,
                MIDDLEWARE[slice->op].name, scores[slice->op]);
    }
}

static void run_middleware_loop(MiddlewareRun *run, int max_steps, int reentry){
    PlanState *ps = run->ps;
    State *st = ps->st;
    uint8_t stalled_op[PLAN_OP_COUNT] = {0};
    int prev_op = -1;
    int prev_fd_n = -1;
    int prev_flags = -1;
    Bits prev_slice = {0};
    PlannerDeficits prev_d = {0};

    for (int step = 0; step < max_steps && !envelope_hit(st); step++) {
        if (run->dirty_orient) {
            lp_stage_orient(ps);
            lp_stage_route(ps);
            run->dirty_orient = 0;
        }
        PlannerDeficits d = measure_deficits(ps, ps->spec_done || ps->disc_done, ps->layer_round_next > 1);
        if (envelope_hit(st)) break;
        int cur_flags = (ps->walk_done ? 1 : 0) | (ps->ctx_done ? 2 : 0) |
                        (ps->spec_done ? 4 : 0) | (ps->scan_done ? 8 : 0) |
                        (ps->relax_done ? 16 : 0) | (ps->disc_done ? 32 : 0) |
                        (ps->ordered_checked ? 64 : 0);
        if (prev_op > PLAN_OP_EMIT && prev_op < PLAN_OP_COUNT &&
            ps->fd->n == prev_fd_n && cur_flags == prev_flags &&
            bit_equal(&prev_slice, &d.anchor_occ) &&
            fabs(d.uncovered - prev_d.uncovered) <= 1e-9 &&
            fabs(d.disconnected - prev_d.disconnected) <= 1e-9 &&
            fabs(d.entropy - prev_d.entropy) <= 1e-9 &&
            fabs(d.dead_end - prev_d.dead_end) <= 1e-9 &&
            fabs(d.low_mass - prev_d.low_mass) <= 1e-9) {
            stalled_op[prev_op] = 1;
        }
        double scores[PLAN_OP_COUNT];
        for (int op = 0; op < PLAN_OP_COUNT; op++) {
            scores[op] = (!stalled_op[op] && MIDDLEWARE[op].can_run(ps, &d))
                ? MIDDLEWARE[op].score(ps, &d) : 0.0;
        }
        int chosen = PLAN_OP_EMIT;
        for (int op = 1; op < PLAN_OP_COUNT; op++) {
            if (scores[op] > scores[chosen] + 1e-12) chosen = op;
        }
        LpStageSlice slice = {
            .target_occ = MIDDLEWARE[chosen].slice_of(ps, &d),
            .op = chosen,
        };
        emit_planner_receipt(ps, step, reentry, &d, scores, &slice);
        if (chosen == PLAN_OP_EMIT) break;
        prev_op = chosen;
        prev_fd_n = ps->fd->n;
        prev_flags = cur_flags;
        prev_slice = d.anchor_occ;
        prev_d = d;
        MIDDLEWARE[chosen].invoke(run, &d, &slice);
    }
    if (run->dirty_orient && !envelope_hit(st)) {
        lp_stage_orient(ps);
        lp_stage_route(ps);
        run->dirty_orient = 0;
    }
}

void lp_program_planner_run(const InternalFirmware *image, PlanState *ps,
                            int expand_pending, int plan_pending, int want_times){
    State *st = ps->st;
    const Firmware *fw = st->fw;
    st->npos = st->nocc;
    ps->layer_round_next = 1;
    ps->relax_done = ps->walk_done = ps->ctx_done = ps->spec_done = ps->scan_done = ps->disc_done = 0;
    ps->reentry_count = 0;

    if (!plan_pending) {
        lp_internal_report_skipped(image, ps->req->receipt_out);
        return;
    }

    lp_stage_orient(ps);
    lp_stage_route(ps);

    MiddlewareRun run = { .ps = ps };
    if (expand_pending && !envelope_hit(st)) {
        int max_steps = (fw->rounds > 0 ? fw->rounds : 1) + 5;
        run_middleware_loop(&run, max_steps, 0);
    }

    if (want_times && st->trace_out)
        fprintf(st->trace_out, "[TIME] planner layers=%.1fms walk=%.1fms context=%.1fms scan=%.1fms\n",
                run.t_layers * 1000.0, run.t_walk * 1000.0, run.t_ctx * 1000.0, run.t_scan * 1000.0);

    lp_internal_report_executed(image, ps->req->receipt_out,
                                run.ran_expand, run.ran_walk, run.ran_ctx, run.ran_spec,
                                1, 1, run.ran_scan);
}

void lp_program_planner_reenter(const InternalFirmware *image, PlanState *ps, int want_times){
    (void)image;
    if (!ps || !ps->st || envelope_hit(ps->st)) return;
    if (ps->reentry_count >= 2) return;
    ps->reentry_count++;
    /* Re-arm bounded expansion & orientation on newly recoupled frontier for remaining open anchors */
    ps->walk_done = 0;
    ps->ctx_done = 0;
    ps->disc_done = 0;
    MiddlewareRun run = { .ps = ps, .dirty_orient = 1 };
    run_middleware_loop(&run, 3, ps->reentry_count);
    if (want_times && ps->st->trace_out)
        fprintf(ps->st->trace_out, "[TIME] planner_reenter[%d] layers=%.1fms walk=%.1fms context=%.1fms scan=%.1fms\n",
                ps->reentry_count, run.t_layers * 1000.0, run.t_walk * 1000.0, run.t_ctx * 1000.0, run.t_scan * 1000.0);
}
