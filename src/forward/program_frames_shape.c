/* Four-plane 4D structural-role trajectory analogy for clause binding.
 *
 * When a premise clause uses a verb lacking an exact PropBank example matching
 * the clause's argument structure (e.g. a 2-arg or unseen verb used in a 3-arg
 * prepositional construction), project the clause onto its ordered 4D S^3
 * structural-role trajectory from tier0.highway (UPOS bank coords + overt case
 * marker IDs), check O(1) vnrole bank compatibility against the premise verb's
 * attested senses, retrieve witnessed peer constructions carrying the question's
 * thematic roles, and align them via sub-trajectory Frechet (lp_frechet4_sub),
 * DTW (lp_dtw4), Hausdorff (lp_hausdorff4), and intrinsic Karcher mean cohesion
 * (lp_karcher_mean4). Conflicts fail closed (ambiguous = 1). Zero hardcoded words. */
#include "program_frames_internal.h"
#include <unicode/uchar.h>

typedef struct {
    int occ;
    int adp_occ;
    lp_id adp_id;
} PremArg;

typedef struct {
    int clause_idx;
    int pred;
    int before;
    int nargs;
    int shared_idx;
    PremArg args[FW_CHAIN];
    lp_id det_claims[16];
    int ndet;
    double curve[4 * (FW_CHAIN * 2 + 1)];
    size_t ncurve;
} PremShape;

typedef struct {
    lp_id sense, example;
    lp_id focus_slot, shared_slot;
    Strand focus_role_claim, shared_role_claim, pred_claim;
    Strand arg_claims[FW_CHAIN];
    lp_id slots[FW_CHAIN];
    lp_id markers[FW_CHAIN];
    lp_id marker_tags[FW_CHAIN];
    int before, n;
    double conf;
} PeerTemplate;
typedef lp_vec(PeerTemplate) PeerTemplates;

typedef struct {
    int shared_occ;
    lp_id q_sense, q_focus_slot, q_shared_slot;
    const Frame *q_frame;
    lp_id focus_roles[16];
    const RolePath *focus_rp[16];
    int nfocus_roles;
    lp_id shared_roles[16];
    const RolePath *shared_rp[16];
    int nshared_roles;
    uint64_t focus_vnroles;
    uint64_t shared_vnroles;
} RoleTarget;

static int unit_coord_of(const lp_tier0_record *rec, double out[4]){
    if (!rec) return 0;
    lp_coord c;
    memcpy(c.m, rec->m, sizeof c.m);
    lp_coord_xyzm(&c, out);
    double n2 = ((out[0] * out[0] + out[1] * out[1]) + out[2] * out[2]) + out[3] * out[3];
    if (!(n2 > 1e-24)) return 0;
    double inv = 1.0 / sqrt(n2);
    for (int d = 0; d < 4; d++) out[d] *= inv;
    return 1;
}

static int word_ci_eq(const Evidence *e, int a, int b){
    if (eq(e->words[a].id, e->words[b].id)) return 1;
    const FrameWord *wa = &e->words[a], *wb = &e->words[b];
    if (!wa->bytes || !wa->len || !wb->bytes || !wb->len) return 0;
    size_t pa = 0, pb = 0;
    while (pa < wa->len && pb < wb->len) {
        uint32_t ca, cb;
        if (!lp_utf8_next(wa->bytes, wa->len, &pa, &ca) ||
            !lp_utf8_next(wb->bytes, wb->len, &pb, &cb)) return 0;
        if (u_tolower((UChar32)ca) != u_tolower((UChar32)cb)) return 0;
    }
    return pa == wa->len && pb == wb->len;
}

static int slot_has_alias(const Evidence *e, lp_id slot){
    for (size_t k = 0; k < e->roles.n; k++)
        if (e->roles.v[k].alias && eq(e->roles.v[k].label->a, slot)) return 1;
    return 0;
}

static void collect_slot_roles(const Evidence *e, lp_id slot, lp_id *out_ids,
                               const RolePath **out_rps, int *nout, int cap){
    int want_alias = slot_has_alias(e, slot);
    for (size_t k = 0; k < e->roles.n && *nout < cap; k++) {
        const RolePath *rp = &e->roles.v[k];
        if (rp->alias != want_alias || !eq(rp->label->a, slot)) continue;
        int dup = 0;
        for (int j = 0; j < *nout && !dup; j++) dup = eq(out_ids[j], rp->label->b);
        if (!dup) {
            out_ids[*nout] = rp->label->b;
            if (out_rps) out_rps[*nout] = rp;
            (*nout)++;
        }
    }
}

static uint64_t slot_vnrole_mask(const Evidence *e, const lp_list *vnrole_list, lp_id slot){
    if (!vnrole_list) return 0;
    uint64_t bits = 0;
    for (size_t i = 0; i < e->links.n; i++) {
        const Strand *x = &e->links.v[i];
        if (!eq(x->a, slot)) continue;
        int64_t s = lp_highway_slot(e->hw, vnrole_list, &x->b);
        if (s >= 0 && s < 64) bits |= (UINT64_C(1) << (unsigned)s);
    }
    return bits;
}

static uint64_t verb_vnrole_mask(const Evidence *e, const lp_list *vnrole_list, const Clause *c){
    if (!vnrole_list || c->predicate < 0) return 0;
    lp_id pid = clause_pred_id(e, c);
    uint64_t bits = 0;
    for (size_t i = 0; i < e->senses.n; i++) {
        const Strand *s = &e->senses.v[i];
        lp_id form = s->bridge ? e->bridges.v[s->bridge - 1].source.a : s->a;
        if (!eq(pid, form) && !edge(&e->lemmas, pid, e->schema[FB_LEMMA], form)) continue;
        for (size_t j = 0; j < e->slots.n; j++) {
            if (!eq(e->slots.v[j].a, s->b)) continue;
            bits |= slot_vnrole_mask(e, vnrole_list, e->slots.v[j].b);
        }
    }
    return bits;
}

static int verb_has_role_overlap(const Evidence *e, const Clause *c, const RoleTarget *rt){
    if (c->predicate < 0) return 0;
    lp_id pid = clause_pred_id(e, c);
    for (size_t i = 0; i < e->senses.n; i++) {
        const Strand *s = &e->senses.v[i];
        lp_id form = s->bridge ? e->bridges.v[s->bridge - 1].source.a : s->a;
        if (!eq(pid, form) && !edge(&e->lemmas, pid, e->schema[FB_LEMMA], form)) continue;
        for (size_t j = 0; j < e->slots.n; j++) {
            if (!eq(e->slots.v[j].a, s->b)) continue;
            lp_id sl = e->slots.v[j].b;
            for (size_t k = 0; k < e->roles.n; k++) {
                if (!eq(e->roles.v[k].label->a, sl)) continue;
                lp_id lbl = e->roles.v[k].label->b;
                for (int r = 0; r < rt->nshared_roles; r++) if (eq(lbl, rt->shared_roles[r])) return 1;
                for (int r = 0; r < rt->nfocus_roles; r++) if (eq(lbl, rt->focus_roles[r])) return 1;
            }
            for (size_t k = 0; k < e->links.n; k++) {
                if (!eq(e->links.v[k].a, sl)) continue;
                lp_id lbl = e->links.v[k].b;
                for (int r = 0; r < rt->nshared_roles; r++) if (eq(lbl, rt->shared_roles[r])) return 1;
                for (int r = 0; r < rt->nfocus_roles; r++) if (eq(lbl, rt->focus_roles[r])) return 1;
            }
        }
    }
    return 0;
}

static int locate_span(Reader *rd, const lp_id *example, size_t count, lp_id phrase, Ids *scratch){
    int match = -1;
    for (size_t i = 0; i < count; i++) if (eq(example[i], phrase)) {
        if (match >= 0) return -1;
        match = (int)i;
    }
    if (match >= 0) return match;
    size_t n = reader_parts(rd, &phrase, NULL, 0);
    if (!n || n > count) return -1;
    lp_vec_reserve(scratch, n);
    if (reader_parts(rd, &phrase, scratch->v, n) != n) return -1;
    for (size_t i = 0; i + n <= count; i++) if (!memcmp(example + i, scratch->v, n * sizeof(lp_id))) {
        if (match >= 0) return -1;
        match = (int)i;
    }
    return match;
}

typedef struct {
    int pos;
    lp_id slot, first;
    Strand arg_claim;
} RawArg;

static int cmp_raw_arg(const void *a, const void *b){
    return ((const RawArg *)a)->pos - ((const RawArg *)b)->pos;
}

typedef struct {
    lp_id sense, focus_slot, shared_slot;
    Strand focus_claim, shared_claim;
    double score;
} PeerSense;

static int cmp_peer_sense(const void *a, const void *b){
    const PeerSense *x = a, *y = b;
    if (x->score != y->score) return x->score > y->score ? -1 : 1;
    return memcmp(x->sense.b, y->sense.b, sizeof(lp_id));
}

/* Build ordered 4D S^3 structural-role curve for a template and check alignment
 * against PremShape via sub-trajectory Frechet, DTW, Hausdorff, and exact
 * overt case-marker agreement. Returns 1 if matched, setting *out_ans_occ. */
static int match_template_curve(const PremShape *prem, const PeerTemplate *t,
                                const double u_nom[4], const double u_verb[4], const double u_adp[4],
                                int *out_ans_occ, double *out_frechet, double *out_dtw, double *out_haus){
    if (t->n < prem->nargs || t->before < prem->before) return 0;
    double tcurve[4 * (FW_CHAIN * 2 + 1)];
    int v_arg[FW_CHAIN * 2 + 1];
    size_t nt = 0;
    for (int i = 0; i < t->before; i++) {
        memcpy(tcurve + 4 * nt, u_nom, 32);
        v_arg[nt++] = i;
    }
    size_t verb_v = nt;
    memcpy(tcurve + 4 * nt, u_verb, 32);
    v_arg[nt++] = -1;
    for (int i = t->before; i < t->n; i++) {
        if (!missing(t->markers[i])) {
            memcpy(tcurve + 4 * nt, u_adp, 32);
            v_arg[nt++] = i;
        }
        memcpy(tcurve + 4 * nt, u_nom, 32);
        v_arg[nt++] = i;
    }

    size_t ms = 0, me = 0;
    double d_sub = lp_frechet4_sub(prem->curve, prem->ncurve, tcurve, nt, &ms, &me);
    if (!(d_sub < 1e-6) || me < ms) return 0;
    size_t sub_len = me - ms + 1;
    if (sub_len != prem->ncurve) return 0;
    /* Verify the matched sub-trajectory aligns verb-to-verb and maps a contiguous
     * slice of template arguments 1-to-1 onto prem->args[0..prem->nargs-1]. */
    if (ms + (size_t)prem->before != verb_v) return 0;
    int a0 = t->before - prem->before;
    if (a0 < 0 || a0 + prem->nargs > t->n) return 0;

    /* Exact overt case-marker identity on every aligned post-verbal argument. */
    for (int i = prem->before; i < prem->nargs; i++) {
        const PremArg *pa = &prem->args[i];
        lp_id tmk = t->markers[a0 + i];
        if (pa->adp_occ >= 0) {
            if (missing(tmk) || !eq(tmk, pa->adp_id)) return 0;
        } else {
            if (!missing(tmk)) return 0;
        }
    }

    /* Aligned shared argument MUST carry the question's shared role, and a distinct
     * aligned argument MUST carry the question's focus role. */
    if (!eq(t->slots[a0 + prem->shared_idx], t->shared_slot)) return 0;
    int focus_i = -1;
    for (int i = 0; i < prem->nargs; i++) {
        if (eq(t->slots[a0 + i], t->focus_slot)) { focus_i = i; break; }
    }
    if (focus_i < 0 || focus_i == prem->shared_idx) return 0;

    size_t dtw_steps = 0;
    double d_dtw = lp_dtw4(prem->curve, prem->ncurve, tcurve + 4 * ms, sub_len, &dtw_steps);
    double d_haus = lp_hausdorff4(prem->curve, prem->ncurve, tcurve + 4 * ms, sub_len);
    *out_ans_occ = prem->args[focus_i].occ;
    if (out_frechet) *out_frechet = d_sub;
    if (out_dtw) *out_dtw = dtw_steps ? d_dtw / (double)dtw_steps : d_dtw;
    if (out_haus) *out_haus = d_haus;
    return 1;
}

static void add_local_templates(const Evidence *e, const Frames *patterns, const RoleTarget *rt,
                                PeerTemplates *out, lp_idmap *adp_tests, lp_id adp_id){
    for (size_t i = 0; i < patterns->n; i++) {
        const Frame *f = &patterns->v[i];
        if (f->n < 2 || f->before < 1 || f->n > FW_CHAIN) continue;
        lp_id fslot = {{0}}, sslot = {{0}};
        Strand fclaim = {0}, sclaim = {0};
        for (int a = 0; a < f->n; a++) {
            lp_id sl = f->args[a].arg->rel;
            lp_id rids[16]; const RolePath *rps[16]; int nr = 0;
            collect_slot_roles(e, sl, rids, rps, &nr, 16);
            for (int r = 0; r < nr; r++) {
                if (missing(fslot)) {
                    for (int q = 0; q < rt->nfocus_roles; q++) {
                        if (eq(rids[r], rt->focus_roles[q])) {
                            fslot = sl;
                            if (rps[r] && rps[r]->label) fclaim = *rps[r]->label;
                            break;
                        }
                    }
                }
                if (missing(sslot)) {
                    for (int q = 0; q < rt->nshared_roles; q++) {
                        if (eq(rids[r], rt->shared_roles[q])) {
                            sslot = sl;
                            if (rps[r] && rps[r]->label) sclaim = *rps[r]->label;
                            break;
                        }
                    }
                }
            }
        }
        if (missing(fslot) || missing(sslot) || eq(fslot, sslot)) continue;
        PeerTemplate pt = {0};
        pt.sense = f->sense;
        pt.example = f->example;
        pt.focus_slot = fslot;
        pt.shared_slot = sslot;
        pt.focus_role_claim = fclaim;
        pt.shared_role_claim = sclaim;
        if (f->predicate) pt.pred_claim = *f->predicate;
        pt.before = f->before;
        pt.n = f->n;
        if (!(fclaim.confidence > 0.0) || !(sclaim.confidence > 0.0)) continue;
        pt.conf = lp_cond_series(fclaim.confidence, sclaim.confidence);
        for (int a = 0; a < f->n; a++) {
            pt.slots[a] = f->args[a].arg->rel;
            pt.arg_claims[a] = *f->args[a].arg;
            if (a >= f->before && !missing(f->args[a].first)) {
                pt.markers[a] = f->args[a].first;
                lp_id tag_id = pair_id(f->args[a].first, adp_id);
                pt.marker_tags[a] = tag_id;
                lp_idmap_put(adp_tests, &tag_id, NULL);
            }
        }
        lp_push(out, pt);
    }
}

static void fetch_substrate_peer_templates(Evidence *e, const RoleTarget *rt, const lp_list *pb,
                                           lp_idmap *seen_senses, PeerTemplates *out,
                                           lp_idmap *adp_tests, lp_id adp_id){
    State *st = e->st;
    Reader *rd = st->rd;
    if (!rt->nfocus_roles || !rt->nshared_roles || !pb || !rd || !room(e)) return;

    /* Probe 1: tier >= 3 claims holding focus_roles (e.g. [slot, recipient] or [slot, alias, recipient]). */
    int nh = 0;
    int *hub = lp_zalloc((size_t)rt->nfocus_roles * 2 * sizeof *hub);
    Hold *h = holds_capped_scoped(st->pg, rt->focus_roles, rt->nfocus_roles, 2048, 3, 1,
                                  st->witness_scope, st->nwitness_scope, st->witness_scoped, hub, &nh);
    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh;
    lp_free(hub);
    if (!nh) { holds_free(h, nh); return; }

    typedef struct { lp_id slot; Strand claim; } FocusSlotCand;
    lp_vec(FocusSlotCand) fcands = {0};
    lp_idmap *fslot_set = lp_idmap_new();
    for (int i = 0; i < nh; i++) {
        if (!h[i].claim || !h[i].stood || h[i].matches <= 0 || !(h[i].r.rating > LP_GLICKO_RATING)) continue;
        lp_path p = lp_path_of(h[i].path, (size_t)h[i].path_len);
        lp_id sl = {{0}}, lbl = {{0}}, rel = {{0}};
        if (p.n == 2) { sl = lp_path_id(p, 0); lbl = lp_path_id(p, 1); }
        else if (p.n == 3 && eq(lp_path_id(p, 1), e->schema[FB_ALIAS])) {
            sl = lp_path_id(p, 0); rel = lp_path_id(p, 1); lbl = lp_path_id(p, 2);
        } else continue;
        int ok_lbl = 0;
        for (int r = 0; r < rt->nfocus_roles && !ok_lbl; r++) ok_lbl = eq(lbl, rt->focus_roles[r]);
        if (!ok_lbl) continue;
        double conf = lp_confidence(&h[i].r, st->fw->k);
        if (!(conf > 0.0)) continue;
        bool fresh;
        lp_idmap_put(fslot_set, &sl, &fresh);
        if (fresh) {
            Strand sc = { h[i].entity, sl, rel, lbl, conf, 1.0, 0 };
            lp_push(&fcands, ((FocusSlotCand){ sl, sc }));
        }
    }
    holds_free(h, nh);
    if (!fcands.n || !room(e)) {
        lp_vec_free(&fcands); lp_idmap_free(fslot_set);
        return;
    }

    /* Prefetch slot pairs [peer_sense, arg_num] to identify valid PropBank peer senses. */
    uint64_t prev_t = reader_trips(rd);
    reader_prefetch_direct(rd, lp_idmap_keys(fslot_set), lp_idmap_count(fslot_set));
    uint64_t dt = reader_trips(rd) - prev_t;
    st->trips += dt; st->work.db_probes += dt;

    typedef struct { lp_id focus_slot; Strand focus_claim; } SenseFocus;
    lp_idmap *cand_senses = lp_idmap_sized(sizeof(SenseFocus));
    for (size_t i = 0; i < fcands.n; i++) {
        lp_id parts[2];
        if (reader_parts(rd, &fcands.v[i].slot, NULL, 0) != 2 ||
            reader_parts(rd, &fcands.v[i].slot, parts, 2) != 2) continue;
        if (lp_highway_slot(e->hw, pb, &parts[0]) < 0) continue;
        if (lp_idmap_find(seen_senses, &parts[0]) >= 0) continue;
        bool fresh;
        SenseFocus *sf = lp_idmap_get(cand_senses, &parts[0], &fresh);
        if (fresh || fcands.v[i].claim.confidence > sf->focus_claim.confidence) {
            sf->focus_slot = fcands.v[i].slot;
            sf->focus_claim = fcands.v[i].claim;
        }
    }
    lp_vec_free(&fcands);
    lp_idmap_free(fslot_set);
    if (!lp_idmap_count(cand_senses) || !room(e)) { lp_idmap_free(cand_senses); return; }

    /* Probe 2: collect all argument slots of candidate peer senses in one batched lookup. */
    Strands pslots = {0};
    collect(e, cand_senses, &e->schema[FB_SLOT], &pslots);
    if (!pslots.n || !room(e)) { lp_vec_free(&pslots); lp_idmap_free(cand_senses); return; }

    /* Probe 3: batch-verify which peer slots carry a shared_role ([slot, R] or [slot, alias, R]). */
    typedef struct { size_t sense_idx; lp_id slot; lp_id test_id; int is_alias; lp_id role; } SharedProbe;
    lp_vec(SharedProbe) sprobes = {0};
    lp_idmap *stest_map = lp_idmap_new();
    for (size_t i = 0; i < pslots.n; i++) {
        int64_t si = lp_idmap_find(cand_senses, &pslots.v[i].a);
        if (si < 0) continue;
        const SenseFocus *sf = lp_idmap_at(cand_senses, (size_t)si);
        if (eq(pslots.v[i].b, sf->focus_slot)) continue;
        for (int r = 0; r < rt->nshared_roles; r++) {
            lp_id p2 = pair_id(pslots.v[i].b, rt->shared_roles[r]);
            lp_idmap_put(stest_map, &p2, NULL);
            lp_push(&sprobes, ((SharedProbe){ (size_t)si, pslots.v[i].b, p2, 0, rt->shared_roles[r] }));
            lp_id p3 = triple_id(pslots.v[i].b, e->schema[FB_ALIAS], rt->shared_roles[r]);
            lp_idmap_put(stest_map, &p3, NULL);
            lp_push(&sprobes, ((SharedProbe){ (size_t)si, pslots.v[i].b, p3, 1, rt->shared_roles[r] }));
        }
    }
    size_t nst = lp_idmap_count(stest_map);
    lp_vec(PeerSense) peers = {0};
    if (nst > 0 && room(e)) {
        const lp_id *st_keys = lp_idmap_keys(stest_map);
        lp_rating *rs = lp_alloc(nst * sizeof *rs);
        uint8_t *ok = lp_zalloc(nst);
        for (size_t at = 0; at < nst && room(e); ) {
            size_t len = nst - at;
            if (len > DB_ID_WINDOW) len = DB_ID_WINDOW;
            standings_of_ids(st->pg, st_keys + at, (int)len,
                             st->witness_scope, st->nwitness_scope, st->witness_scoped,
                             rs + at, NULL, ok + at);
            st->trips++; st->work.db_probes++;
            at += len;
        }
        lp_idmap *best_peer = lp_idmap_sized(sizeof(PeerSense));
        for (size_t i = 0; i < sprobes.n; i++) {
            int64_t ti = lp_idmap_find(stest_map, &sprobes.v[i].test_id);
            if (ti < 0 || !ok[ti] || !(rs[ti].rating > LP_GLICKO_RATING)) continue;
            double sc = lp_confidence(&rs[ti], st->fw->k);
            if (!(sc > 0.0)) continue;
            lp_id sense_id = *lp_idmap_key(cand_senses, sprobes.v[i].sense_idx);
            const SenseFocus *sf = lp_idmap_at(cand_senses, sprobes.v[i].sense_idx);
            double comb = lp_cond_series(sf->focus_claim.confidence, sc);
            bool fresh;
            PeerSense *ps = lp_idmap_get(best_peer, &sense_id, &fresh);
            if (fresh || comb > ps->score) {
                ps->sense = sense_id;
                ps->focus_slot = sf->focus_slot;
                ps->shared_slot = sprobes.v[i].slot;
                ps->focus_claim = sf->focus_claim;
                ps->shared_claim = (Strand){
                    sprobes.v[i].test_id, sprobes.v[i].slot,
                    sprobes.v[i].is_alias ? e->schema[FB_ALIAS] : (lp_id){{0}},
                    sprobes.v[i].role, sc, 1.0, 0
                };
                ps->score = comb;
            }
        }
        for (size_t i = 0; i < lp_idmap_count(best_peer); i++)
            lp_push(&peers, *(const PeerSense *)lp_idmap_at(best_peer, i));
        lp_idmap_free(best_peer);
        lp_free(rs); lp_free(ok);
    }
    lp_vec_free(&sprobes);
    lp_idmap_free(stest_map);
    lp_idmap_free(cand_senses);
    if (!peers.n || !room(e)) { lp_vec_free(&peers); lp_vec_free(&pslots); return; }

    lp_sort(peers.v, peers.n, sizeof *peers.v, cmp_peer_sense);
    size_t keep_peers = peers.n < 24u ? peers.n : 24u;

    /* Probe 4: collect example argument links for all slots of the surviving peer senses. */
    lp_idmap *surv_senses = lp_idmap_sized(sizeof(size_t));
    for (size_t i = 0; i < keep_peers; i++) {
        size_t *idx = lp_idmap_get(surv_senses, &peers.v[i].sense, NULL);
        *idx = i;
    }
    lp_idmap *surv_slots = lp_idmap_sized(sizeof(size_t));
    for (size_t i = 0; i < pslots.n; i++) {
        const size_t *pi = lp_idmap_lookup(surv_senses, &pslots.v[i].a);
        if (!pi) continue;
        size_t *sp = lp_idmap_get(surv_slots, &pslots.v[i].b, NULL);
        *sp = *pi;
    }
    Strands plinks = {0}, ppreds = {0};
    collect(e, surv_slots, NULL, &plinks);
    lp_idmap *ex_map = lp_idmap_new();
    for (size_t i = 0; i < plinks.n; i++) {
        if (!missing(plinks.v[i].rel) && lp_idmap_find(surv_slots, &plinks.v[i].rel) >= 0)
            lp_idmap_put(ex_map, &plinks.v[i].a, NULL);
    }
    collect(e, ex_map, &e->schema[FB_PREDICATE], &ppreds);

    /* Prefetch examples, predicates, and argument spans in one batched reader call. */
    lp_idmap *pref = lp_idmap_new();
    for (size_t i = 0; i < ppreds.n; i++) {
        lp_idmap_put(pref, &ppreds.v[i].a, NULL);
        lp_idmap_put(pref, &ppreds.v[i].b, NULL);
    }
    for (size_t i = 0; i < plinks.n; i++) {
        if (lp_idmap_find(ex_map, &plinks.v[i].a) >= 0 && lp_idmap_find(surv_slots, &plinks.v[i].rel) >= 0)
            lp_idmap_put(pref, &plinks.v[i].b, NULL);
    }
    if (lp_idmap_count(pref) && room(e)) {
        prev_t = reader_trips(rd);
        reader_prefetch_direct(rd, lp_idmap_keys(pref), lp_idmap_count(pref));
        dt = reader_trips(rd) - prev_t;
        st->trips += dt; st->work.db_probes += dt;
    }
    lp_idmap_free(pref);

    /* Materialize peer templates in example token order (matching lp_pf_templates). */
    Ids scratch = {0}, ex_words = {0};
    for (size_t i = 0; i < ppreds.n; i++) {
        const Strand *p = &ppreds.v[i];
        size_t nw = reader_parts(rd, &p->a, NULL, 0);
        if (!nw || nw > 256) continue;
        lp_vec_reserve(&ex_words, nw);
        if (reader_parts(rd, &p->a, ex_words.v, nw) != nw) continue;
        int vi = locate_span(rd, ex_words.v, nw, p->b, &scratch);
        if (vi < 0) continue;

        /* Identify which peer sense(s) annotate this example. */
        for (size_t pi = 0; pi < keep_peers; pi++) {
            const PeerSense *ps = &peers.v[pi];
            RawArg rargs[FW_CHAIN];
            int nr = 0, before = 0, invalid = 0, has_focus = 0, has_shared = 0;
            for (size_t li = 0; li < plinks.n; li++) {
                const Strand *x = &plinks.v[li];
                if (!eq(x->a, p->a)) continue;
                const size_t *owner = lp_idmap_lookup(surv_slots, &x->rel);
                if (!owner || *owner != pi) continue;
                if (eq(x->b, e->schema[FB_NULL_ARGUMENT])) { invalid = 1; break; }
                int pos = locate_span(rd, ex_words.v, nw, x->b, &scratch);
                if (pos < 0 || pos == vi || nr >= FW_CHAIN) { invalid = 1; break; }
                if (pos < vi) before++;
                lp_id first = {{0}};
                if (!eq(ex_words.v[pos], x->b)) {
                    size_t width = reader_parts(rd, &x->b, NULL, 0);
                    if (!width || width > nw - (size_t)pos) { invalid = 1; break; }
                    first = ex_words.v[pos];
                }
                if (eq(x->rel, ps->focus_slot)) has_focus = 1;
                if (eq(x->rel, ps->shared_slot)) has_shared = 1;
                rargs[nr++] = (RawArg){ pos, x->rel, first, *x };
            }
            if (invalid || !has_focus || !has_shared || !before || before >= nr) continue;
            lp_sort(rargs, (size_t)nr, sizeof *rargs, cmp_raw_arg);
            for (int a = 1; a < nr; a++) if (rargs[a].pos == rargs[a - 1].pos) invalid = 1;
            if (invalid) continue;

            PeerTemplate pt = {0};
            pt.sense = ps->sense;
            pt.example = p->a;
            pt.focus_slot = ps->focus_slot;
            pt.shared_slot = ps->shared_slot;
            pt.focus_role_claim = ps->focus_claim;
            pt.shared_role_claim = ps->shared_claim;
            pt.pred_claim = *p;
            pt.before = before;
            pt.n = nr;
            pt.conf = lp_cond_series(ps->score, p->confidence);
            for (int a = 0; a < nr; a++) {
                pt.slots[a] = rargs[a].slot;
                pt.arg_claims[a] = rargs[a].arg_claim;
                if (a >= before && !missing(rargs[a].first)) {
                    pt.markers[a] = rargs[a].first;
                    lp_id tag_id = pair_id(rargs[a].first, adp_id);
                    pt.marker_tags[a] = tag_id;
                    lp_idmap_put(adp_tests, &tag_id, NULL);
                }
            }
            lp_push(out, pt);
        }
    }

    lp_vec_free(&scratch); lp_vec_free(&ex_words);
    lp_idmap_free(ex_map); lp_idmap_free(surv_slots); lp_idmap_free(surv_senses);
    lp_vec_free(&ppreds); lp_vec_free(&plinks); lp_vec_free(&peers); lp_vec_free(&pslots);
}

int lp_pf_try_structural_analogy(Evidence *e, const Clause *cs, int nc, int focus,
                                 const Frames *patterns, const Frames *questions, Solution *out){
    if (!e || !e->st || !e->hw || !e->upos || !cs || nc < 2 || focus < 0 ||
        !out || out->answer >= 0 || out->ambiguous || !room(e)) return 0;

    const lp_list *pb = lp_highway_list(e->hw, "pbroleset");
    const lp_list *vnrole_list = lp_highway_list(e->hw, "vnrole");
    const lp_tier0_record *r_nom = lp_highway_at(e->hw, e->upos->list, LP_UPOS_SLOT_NOUN);
    const lp_tier0_record *r_verb = lp_highway_at(e->hw, e->upos->list, LP_UPOS_SLOT_VERB);
    const lp_tier0_record *r_adp = lp_highway_at(e->hw, e->upos->list, LP_UPOS_SLOT_ADP);
    if (!pb || !r_nom || !r_verb || !r_adp) return 0;

    double u_nom[4], u_verb[4], u_adp[4];
    if (!unit_coord_of(r_nom, u_nom) || !unit_coord_of(r_verb, u_verb) || !unit_coord_of(r_adp, u_adp))
        return 0;

    /* 1. Extract the question's target thematic roles (focus_slot -> R_focus, shared_slot -> R_shared). */
    RoleTarget rt = { .shared_occ = -1 };
    if (questions && questions->n > 0) {
        for (size_t qi = 0; qi < questions->n && rt.shared_occ < 0; qi++) {
            const Frame *q = &questions->v[qi];
            if (q->n != 2) continue;
            int fi = -1, si = -1;
            for (int a = 0; a < q->n; a++) {
                if (q->args[a].occ == focus) fi = a;
                else si = a;
            }
            if (fi < 0 || si < 0) continue;
            lp_id fsl = q->args[fi].arg->rel, ssl = q->args[si].arg->rel;
            int nf = 0, ns = 0;
            collect_slot_roles(e, fsl, rt.focus_roles, rt.focus_rp, &nf, 16);
            collect_slot_roles(e, ssl, rt.shared_roles, rt.shared_rp, &ns, 16);
            if (nf > 0 && ns > 0) {
                rt.shared_occ = q->args[si].occ;
                rt.q_sense = q->sense;
                rt.q_focus_slot = fsl;
                rt.q_shared_slot = ssl;
                rt.q_frame = q;
                rt.nfocus_roles = nf;
                rt.nshared_roles = ns;
                rt.focus_vnroles = slot_vnrole_mask(e, vnrole_list, fsl);
                rt.shared_vnroles = slot_vnrole_mask(e, vnrole_list, ssl);
            }
        }
    }
    /* Fallback when question predicate's PropBank examples all have an unmarked trailing
     * 3rd complement (e.g. send.01 on "Who sent the instruction?") or when an unattested
     * [DET, noun] bigram left a bare determiner unstripped in the question clause
     * (e.g. "Who received the crystal?"): clean bare DETs and align [focus, verb, obj]
     * against the question predicate's own patterns in example argument order. */
    if (rt.shared_occ < 0 && patterns && patterns->n > 0) {
        const Clause *qc = &cs[nc - 1];
        int qclean[32], qcn = 0;
        for (int i = 0; i < qc->n && qcn < 32; i++) {
            int o = qc->word[i];
            if (o != qc->predicate && o != focus && i + 1 < qc->n &&
                tag(e, o, LP_UPOS_SLOT_DET) && !tag(e, o, LP_UPOS_SLOT_PRON) &&
                !tag(e, o, LP_UPOS_SLOT_ADP) && !e->words[o].interrogative)
                continue;
            qclean[qcn++] = o;
        }
        if (qc->predicate >= 0 && qcn == 3 && qclean[1] == qc->predicate &&
            (qclean[0] == focus || qclean[2] == focus)) {
            lp_id qpid = clause_pred_id(e, qc);
            int focus_is_subj = (qclean[0] == focus);
            int sh_occ = focus_is_subj ? qclean[2] : qclean[0];
            for (size_t pi = 0; pi < patterns->n && rt.shared_occ < 0; pi++) {
                const Frame *p = &patterns->v[pi];
                if (p->before != 1 || p->n < 2) continue;
                lp_id form = p->sense_link->bridge ? e->bridges.v[p->sense_link->bridge - 1].source.a : p->sense_link->a;
                if (!eq(qpid, form) && !edge(&e->lemmas, qpid, e->schema[FB_LEMMA], form)) continue;
                lp_id fsl = focus_is_subj ? p->args[0].arg->rel : p->args[1].arg->rel;
                lp_id ssl = focus_is_subj ? p->args[1].arg->rel : p->args[0].arg->rel;
                int nf = 0, ns = 0;
                collect_slot_roles(e, fsl, rt.focus_roles, rt.focus_rp, &nf, 16);
                collect_slot_roles(e, ssl, rt.shared_roles, rt.shared_rp, &ns, 16);
                if (nf > 0 && ns > 0) {
                    rt.shared_occ = sh_occ;
                    rt.q_sense = p->sense;
                    rt.q_focus_slot = fsl;
                    rt.q_shared_slot = ssl;
                    rt.q_frame = NULL;
                    rt.nfocus_roles = nf;
                    rt.nshared_roles = ns;
                    rt.shared_vnroles = slot_vnrole_mask(e, vnrole_list, ssl);
                }
            }
        }
    }
    if (rt.shared_occ < 0 || !rt.nfocus_roles || !rt.nshared_roles) return 0;

    /* 2. Project candidate premise clauses onto canonical 4D S^3 structural-role curves
     *    and check O(1) vnrole bank compatibility against the premise verb's attested senses. */
    int qpol = cs[nc - 1].predicate >= 0 ? e->words[cs[nc - 1].predicate].polarity : 0;
    lp_vec(PremShape) prems = {0};
    for (int k = 0; k < nc - 1; k++) {
        const Clause *c = &cs[k];
        if (c->predicate < 0 || e->words[c->predicate].polarity != qpol) continue;
        if (!lp_pf_premise_word_allowed(e, c->predicate)) continue;

        /* O(1) bit-packed vnrole bank + SemLink role gate: if the premise verb ALREADY
         * carries attested VerbNet thematic roles (e.g. watch.01 = {Experiencer, Stimulus}),
         * require overlap with the question's shared argument role (either via vnrole bank
         * bits or SemLink/alias role labels, e.g. specify.01 = {Agent, theme}). Unseen verbs
         * (prem_vn == 0) remain eligible for pure structural-shape analogy. */
        uint64_t prem_vn = verb_vnrole_mask(e, vnrole_list, c);
        uint64_t q_vn = rt.shared_vnroles | rt.focus_vnroles;
        if (prem_vn != 0 && q_vn != 0 &&
            (prem_vn & q_vn) == 0 && !verb_has_role_overlap(e, c, &rt))
            continue;

        /* Clean unstripped bare determiners (e.g. "an instruction") using attested UPOS:DET. */
        int clean[64], cn = 0;
        PremShape ps = { .clause_idx = k, .pred = c->predicate, .shared_idx = -1 };
        for (int i = 0; i < c->n && cn < 64; i++) {
            int o = c->word[i];
            if (o != c->predicate && o != c->focus && i + 1 < c->n &&
                tag(e, o, LP_UPOS_SLOT_DET) && !tag(e, o, LP_UPOS_SLOT_PRON) &&
                !tag(e, o, LP_UPOS_SLOT_ADP) && !e->words[o].interrogative) {
                if (!missing(e->words[o].role_claim) && ps.ndet < 16)
                    ps.det_claims[ps.ndet++] = e->words[o].role_claim;
                continue;
            }
            clean[cn++] = o;
        }
        int vi = -1;
        for (int i = 0; i < cn; i++) if (clean[i] == c->predicate) { vi = i; break; }
        if (vi < 1 || vi >= cn - 1) continue;

        int bad = 0;
        for (int i = 0; i < vi && !bad; i++) {
            int o = clean[i];
            if (tag(e, o, LP_UPOS_SLOT_ADP) || tag(e, o, LP_UPOS_SLOT_CCONJ) ||
                tag(e, o, LP_UPOS_SLOT_PUNCT) || tag(e, o, LP_UPOS_SLOT_VERB) ||
                ps.nargs >= FW_CHAIN) { bad = 1; break; }
            ps.args[ps.nargs++] = (PremArg){ .occ = o, .adp_occ = -1 };
        }
        ps.before = ps.nargs;
        for (int i = vi + 1; i < cn && !bad; ) {
            int o = clean[i];
            if (ps.nargs >= FW_CHAIN) { bad = 1; break; }
            int is_adp = (tag(e, o, LP_UPOS_SLOT_ADP) ||
                          (possible(e, o, LP_UPOS_SLOT_ADP) && !tag(e, o, LP_UPOS_SLOT_DET) &&
                           !tag(e, o, LP_UPOS_SLOT_NOUN) && !tag(e, o, LP_UPOS_SLOT_PROPN) &&
                           !tag(e, o, LP_UPOS_SLOT_PRON) && !tag(e, o, LP_UPOS_SLOT_VERB)));
            if (is_adp && i + 1 < cn) {
                int obj = clean[i + 1];
                if (tag(e, obj, LP_UPOS_SLOT_ADP) || tag(e, obj, LP_UPOS_SLOT_PUNCT) ||
                    tag(e, obj, LP_UPOS_SLOT_VERB)) { bad = 1; break; }
                ps.args[ps.nargs++] = (PremArg){ .occ = obj, .adp_occ = o, .adp_id = e->words[o].id };
                i += 2;
            } else {
                if (tag(e, o, LP_UPOS_SLOT_ADP) || tag(e, o, LP_UPOS_SLOT_CCONJ) ||
                    tag(e, o, LP_UPOS_SLOT_PUNCT) || tag(e, o, LP_UPOS_SLOT_VERB)) { bad = 1; break; }
                ps.args[ps.nargs++] = (PremArg){ .occ = o, .adp_occ = -1 };
                i++;
            }
        }
        if (bad || ps.nargs < 2 || ps.nargs <= ps.before) continue;

        int match_cnt = 0;
        for (int a = 0; a < ps.nargs; a++) {
            if (word_ci_eq(e, ps.args[a].occ, rt.shared_occ)) {
                ps.shared_idx = a;
                match_cnt++;
            }
        }
        if (match_cnt != 1) continue;

        /* Require at least one overt case marker (prepositional argument structure) so
         * bare 2-arg clauses don't cross-bind arbitrary transitive verbs without role evidence. */
        int has_adp = 0;
        for (int a = ps.before; a < ps.nargs; a++) if (ps.args[a].adp_occ >= 0) has_adp = 1;
        if (!has_adp) continue;

        /* Build 4D S^3 structural-role curve for this premise clause. */
        for (int a = 0; a < ps.before; a++) {
            memcpy(ps.curve + 4 * ps.ncurve, u_nom, 32);
            ps.ncurve++;
        }
        memcpy(ps.curve + 4 * ps.ncurve, u_verb, 32);
        ps.ncurve++;
        for (int a = ps.before; a < ps.nargs; a++) {
            if (ps.args[a].adp_occ >= 0) {
                memcpy(ps.curve + 4 * ps.ncurve, u_adp, 32);
                ps.ncurve++;
            }
            memcpy(ps.curve + 4 * ps.ncurve, u_nom, 32);
            ps.ncurve++;
        }
        lp_push(&prems, ps);
    }
    if (!prems.n) { lp_vec_free(&prems); return 0; }

    /* 3. Collect local + substrate peer constructions sharing (R_focus, R_shared). */
    PeerTemplates peers = {0};
    lp_idmap *adp_tests = lp_idmap_new();
    lp_idmap *seen_senses = lp_idmap_new();
    if (patterns && patterns->n > 0) {
        add_local_templates(e, patterns, &rt, &peers, adp_tests, r_adp->id);
        for (size_t i = 0; i < peers.n; i++) lp_idmap_put(seen_senses, &peers.v[i].sense, NULL);
    }
    fetch_substrate_peer_templates(e, &rt, pb, seen_senses, &peers, adp_tests, r_adp->id);
    lp_idmap_free(seen_senses);

    /* Batch-verify all candidate example case markers against [word, ADP] standings. */
    size_t nadp = lp_idmap_count(adp_tests);
    if (nadp > 0 && room(e)) {
        const lp_id *akeys = lp_idmap_keys(adp_tests);
        lp_rating *ars = lp_alloc(nadp * sizeof *ars);
        uint8_t *aok = lp_zalloc(nadp);
        for (size_t at = 0; at < nadp && room(e); ) {
            size_t len = nadp - at;
            if (len > DB_ID_WINDOW) len = DB_ID_WINDOW;
            standings_of_ids(e->st->pg, akeys + at, (int)len,
                             e->st->witness_scope, e->st->nwitness_scope, e->st->witness_scoped,
                             ars + at, NULL, aok + at);
            e->st->trips++; e->st->work.db_probes++;
            at += len;
        }
        for (size_t i = 0; i < nadp; i++) {
            if (aok[i] && ars[i].rating > LP_GLICKO_RATING) remember_annotation(e, akeys[i], &ars[i]);
        }
        for (size_t ti = 0; ti < peers.n; ti++) {
            PeerTemplate *pt = &peers.v[ti];
            for (int a = pt->before; a < pt->n; a++) {
                if (missing(pt->markers[a])) continue;
                int64_t idx = lp_idmap_find(adp_tests, &pt->marker_tags[a]);
                if (idx < 0 || !aok[idx] || !(ars[idx].rating > LP_GLICKO_RATING)) {
                    pt->markers[a] = (lp_id){{0}};
                    pt->marker_tags[a] = (lp_id){{0}};
                }
            }
        }
        lp_free(ars); lp_free(aok);
    }
    lp_idmap_free(adp_tests);

    /* 4. Align premise 4D structural curves against all peer templates and check unanimous consensus. */
    int ans_occ = -1, ans_prem_idx = -1, conflict = 0;
    int matched_templates = 0;
    size_t best_peer_idx = 0;
    double best_peer_conf = -1.0;
    double best_frechet = INFINITY, best_dtw = INFINITY, best_haus = INFINITY;
    lp_idmap *matched_senses = lp_idmap_new();
    double *sense_pts = lp_alloc((size_t)(peers.n ? peers.n : 1) * 4 * sizeof *sense_pts);
    size_t nsense_pts = 0;

    for (size_t pi = 0; pi < prems.n && !conflict; pi++) {
        for (size_t ti = 0; ti < peers.n && !conflict; ti++) {
            int cand_occ = -1;
            double df = 0.0, dd = 0.0, dh = 0.0;
            if (!match_template_curve(&prems.v[pi], &peers.v[ti], u_nom, u_verb, u_adp,
                                      &cand_occ, &df, &dd, &dh))
                continue;
            if (ans_occ >= 0 && !word_ci_eq(e, ans_occ, cand_occ)) {
                conflict = 1;
                break;
            }
            matched_templates++;
            bool fresh_sense;
            lp_idmap_put(matched_senses, &peers.v[ti].sense, &fresh_sense);
            if (fresh_sense) {
                const lp_tier0_record *sr = lp_highway_find(e->hw, &peers.v[ti].sense);
                if (sr && unit_coord_of(sr, sense_pts + 4 * nsense_pts)) nsense_pts++;
            }
            if (ans_occ < 0 || peers.v[ti].conf > best_peer_conf) {
                ans_occ = cand_occ;
                ans_prem_idx = (int)pi;
                best_peer_idx = ti;
                best_peer_conf = peers.v[ti].conf;
                best_frechet = df;
                best_dtw = dd;
                best_haus = dh;
            }
        }
    }

    int solved = 0;
    if (conflict) {
        out->ambiguous = 1;
    } else if (ans_occ >= 0 && ans_prem_idx >= 0) {
        /* Compute intrinsic Karcher mean cohesion over all corroborating peer senses on S^3. */
        double karcher_disp = 0.0;
        if (nsense_pts >= 2) {
            double kmean[4];
            if (lp_karcher_mean4(sense_pts, nsense_pts, kmean)) {
                double sum_ang = 0.0;
                for (size_t i = 0; i < nsense_pts; i++)
                    sum_ang += lp_angle4(sense_pts + 4 * i, kmean);
                karcher_disp = sum_ang / (double)nsense_pts;
            }
        }
        const PremShape *win_p = &prems.v[ans_prem_idx];
        const PeerTemplate *win_t = &peers.v[best_peer_idx];

        out->answer = ans_occ;
        out->focus = focus;
        out->premise = (Frame){ .verb = win_p->pred };
        out->query = rt.q_frame ? *rt.q_frame : (Frame){ .verb = cs[nc - 1].predicate };
        out->strength = 1.0;
        out->weakest = 1.0;

        lp_pf_rely_annotation(e, out, e->focus_claim);
        lp_pf_use_analysis(e, out, &cs[win_p->clause_idx]);
        lp_pf_use_analysis(e, out, &cs[nc - 1]);
        for (int d = 0; d < win_p->ndet; d++) lp_pf_rely_annotation(e, out, win_p->det_claims[d]);
        if (!missing(win_t->focus_role_claim.id)) {
            lp_pf_rely(out, &win_t->focus_role_claim);
            if (out->nsupport < FW_CHAIN * 8) out->support[out->nsupport++] = win_t->focus_role_claim.id;
        }
        if (!missing(win_t->shared_role_claim.id)) {
            lp_pf_rely(out, &win_t->shared_role_claim);
            if (out->nsupport < FW_CHAIN * 8) out->support[out->nsupport++] = win_t->shared_role_claim.id;
        }
        if (!missing(win_t->pred_claim.id)) lp_pf_rely(out, &win_t->pred_claim);
        for (int a = 0; a < win_t->n; a++) {
            if (!missing(win_t->arg_claims[a].id)) lp_pf_rely(out, &win_t->arg_claims[a]);
            if (!missing(win_t->marker_tags[a])) lp_pf_rely_annotation(e, out, win_t->marker_tags[a]);
        }
        for (int r = 0; r < rt.nfocus_roles; r++) {
            if (rt.focus_rp[r] && rt.focus_rp[r]->label) lp_pf_rely(out, rt.focus_rp[r]->label);
        }
        for (int r = 0; r < rt.nshared_roles; r++) {
            if (rt.shared_rp[r] && rt.shared_rp[r]->label) lp_pf_rely(out, rt.shared_rp[r]->label);
        }
        if (out->evidence.n == 0) {
            if (!(best_peer_conf > 0.0)) {
                lp_free(sense_pts);
                lp_idmap_free(matched_senses);
                lp_vec_free(&peers);
                lp_vec_free(&prems);
                return 0;
            }
            out->weakest = best_peer_conf;
            out->strength = out->weakest;
        }
        if (e->st->trace_out) {
            fprintf(e->st->trace_out,
                    "STRUCT_SHAPE peers=%d senses=%zu frechet=%.4f dtw=%.4f hausdorff=%.4f karcher_disp=%.4f answer_occ=%d\n",
                    matched_templates, lp_idmap_count(matched_senses),
                    best_frechet, best_dtw, best_haus, karcher_disp, ans_occ);
        }
        solved = 1;
    }

    lp_free(sense_pts);
    lp_idmap_free(matched_senses);
    lp_vec_free(&peers);
    lp_vec_free(&prems);
    return solved;
}
