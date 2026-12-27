#include "program_stages.h"
#include "program_evidence.h"

int lp_stage_steer(StepState *ss){
    State *st = ss->st;
    Field *fd = ss->fd;
    const lp_highway *hw = ss->hw;
    Firmware *fw = ss->fw_ptr;
    Prop *pp = ss->pp;
    int np = ss->np;

    for (int z = 0; z < np; z++) {
        pp[z].source_uses = 0;
        if (pp[z].kind != P_CHAIN || !fd->m) continue;
        const Cell *x = cell_find(fd, &pp[z].id);
        if (!x) continue;
        if (!pp[z].best_pos && x->best_pos) pp[z].best_pos = x->best_pos;
        if (x->activity_evidence || lp_id_eq(&x->lexical_source, &(lp_id){{0}})) continue;
        const Cell *sense = cell_find(fd, &x->lexical_from);
        if (st->lexical.has_usage) {
            int64_t u = sense ? sense->best_uses : 0;
            if (u <= 0 && !lp_id_eq(&x->lexical_to, &(lp_id){{0}})) u = x->best_uses;
            pp[z].source_uses = u;
        }
        if (sense && !pp[z].best_pos && sense->best_pos) pp[z].best_pos = sense->best_pos;
    }
    if (ss->projection->active || !st->rd) lp_sort(pp, (size_t)np, sizeof(Prop), lp_program_elect);
    if (np > 0 && !ss->projection->active && st->rd) {
        size_t npre = (size_t)np;
        lp_id *top_ids = lp_alloc(npre * sizeof *top_ids);
        uint64_t reader_before = reader_trips(st->rd);
        lp_program_prefetch_proposals(st, fd, pp, npre, top_ids);
        lp_sort(pp, npre, sizeof *pp, lp_program_elect);
        for (size_t z = 0; z < npre; z++) top_ids[z] = pp[z].id;

        const lp_list *lang_list = hw ? lp_highway_list(hw, "language") : NULL;
        if (lang_list) {
            for (size_t z = 0; z < npre; z++) {
                if (pp[z].grounds <= 0 || lp_verified_follow(&pp[z])) continue;
                if (lp_highway_slot(hw, lang_list, &pp[z].id) >= 0) {
                    const Cell *lx_x = fd->m ? cell_find(fd, &pp[z].id) : NULL;
                    int is_lang_tag = !lx_x || lx_x->onward == ROUTE_PROPERTY ||
                                      (lx_x->has_r && is_language_rel(st, &lx_x->rel) &&
                                       lp_id_eq(&lx_x->lexical_to, &(lp_id){{0}}));
                    if (is_lang_tag) { pp[z].grounds = 0; continue; }
                }
                lp_id lparts[2];
                if (reader_field(st->rd, &pp[z].id, 2, 1, &lparts[1]) &&
                    lp_highway_slot(hw, lang_list, &lparts[1]) >= 0 &&
                    reader_field(st->rd, &pp[z].id, 2, 0, &lparts[0])) {
                    int matched_l = (st->nlang == 0);
                    for (int y = 0; y < st->nlang && !matched_l; y++)
                        matched_l = lp_id_eq(&lparts[1], &st->lang[y]);
                    if (!matched_l) { pp[z].grounds = 0; continue; }
                    pp[z].id = lparts[0];
                    top_ids[z] = lparts[0];
                    pp[z].inlang = 1;
                }
            }
            /* Batch-prefetch any unwrapped lparts[0] targets in one probe before
             * lp_program_is_lexical_tuple_id and REALIZE inspect their children. */
            reader_prefetch_direct(st->rd, top_ids, npre);
            if (st->nlang > 0 && st->pg && npre > 0 && fw->language[0][0]) {
                const lp_id lp_lang_rel = fw->id.language[0];
                Ids lq_ids = {0};
                lp_vec(size_t) candidate = {0};
                for (size_t z = 0; z < npre; z++) {
                    if (pp[z].grounds <= 0 || pp[z].inlang) continue;
                    for (int y = 0; y < st->nlang; y++) {
                        lp_id t1[3] = { lp_lang_rel, st->lang[y], top_ids[z] };
                        lp_id t2[3] = { top_ids[z], lp_lang_rel, st->lang[y] };
                        lp_id_compose(t1, 3, lp_vec_add(&lq_ids));
                        lp_id_compose(t2, 3, lp_vec_add(&lq_ids));
                        lp_push(&candidate, z); lp_push(&candidate, z);
                    }
                }
                for (size_t at = 0; at < lq_ids.n;) {
                    size_t len = lq_ids.n - at;
                    if (len > DB_ID_WINDOW) len = DB_ID_WINDOW;
                    if (!require_probes(st, 1)) break;
                    uint8_t *present = lp_alloc(len);
                    lp_rating *rs = lp_alloc(len * sizeof *rs);
                    standings_of_ids(st->pg, lq_ids.v + at, (int)len, st->witness_scope, st->nwitness_scope,
                                     st->witness_scoped, rs, NULL, present);
                    st->trips++; st->work.db_probes++;
                    for (size_t k = 0; k < len; k++) if (present[k]) {
                        st->work.rows_scanned++;
                        if (rs[k].rating > LP_GLICKO_RATING) pp[candidate.v[at + k]].inlang = 1;
                    }
                    lp_free(rs); lp_free(present);
                    at += len;
                }
                lp_vec_free(&lq_ids); lp_vec_free(&candidate);
            }
            /* Also check firmware-declared lexicalization senses (wn-lmf/Sense)
             * for remaining non-inlang proposals so attested lexicon words that
             * do not carry a separate [word, language, lang] triple are not
             * ranked below corpus-frequent words in the same language. */
            if (st->nlang > 0 && st->pg && npre > 0 && fw->lexical[0][0]) {
                Ids wl_ids = {0};
                lp_vec(size_t) wl_idx = {0};
                for (size_t z = 0; z < npre; z++) {
                    if (pp[z].grounds <= 0 || pp[z].inlang) continue;
                    lp_push(&wl_ids, top_ids[z]);
                    lp_push(&wl_idx, z);
                }
                for (size_t at = 0; at < wl_ids.n;) {
                    size_t len = wl_ids.n - at;
                    if (len > DB_ID_WINDOW) len = DB_ID_WINDOW;
                    WordLanguage *wl = lp_zalloc(len * sizeof *wl);
                    word_languages(st, wl_ids.v + at, (int)len, wl);
                    for (size_t k = 0; k < len; k++)
                        if (wl[k].matches) pp[wl_idx.v[at + k]].inlang = 1;
                    lp_free(wl);
                    at += len;
                }
                lp_vec_free(&wl_ids);
                lp_vec_free(&wl_idx);
            }
        }
        uint64_t reads = reader_trips(st->rd) - reader_before;
        st->trips += reads;
        st->work.db_probes += reads;

        /* Only probe candidate posting counts (FW_E_SHARED) when at least two
         * surviving candidates are tied on all higher-priority election criteria. */
        int compare_shared = 0;
        for (int k = 0; k < fw->nelect; k++) compare_shared |= fw->elect[k] == FW_E_SHARED;
        if (compare_shared && st->pg && npre > 1) {
            lp_sort(pp, npre, sizeof *pp, lp_program_elect);
            size_t tied_shared = 1;
            while (tied_shared < npre && lp_program_tied_before(&pp[0], &pp[tied_shared], fw, FW_E_SHARED))
                tied_shared++;
            if (tied_shared > 1) {
                if (!require_probes(st, 1)) {
                    lp_free(top_ids); lp_free(pp); ss->pp = NULL; ss->np = 0;
                    ss->disposition = "truncated: candidate salience budget exhausted";
                    return 0;
                }
                double t_cs0 = now();
                for (size_t z = 0; z < tied_shared; z++) {
                    const Cell *x = cell_find(fd, &pp[z].id);
                    if (x && !lp_id_eq(&x->lexical_source, &(lp_id){{0}}) &&
                        !lp_id_eq(&x->lexical_concept, &(lp_id){{0}})) {
                        top_ids[z] = x->lexical_concept;
                        pp[z].lexical_concept = x->lexical_concept;
                    } else {
                        top_ids[z] = pp[z].id;
                        pp[z].lexical_concept = (lp_id){{0}};
                    }
                    pp[z].meeting_df = 0;
                    pp[z].target_df = 0;
                }
                lp_idmap *concepts = lp_idmap_new();
                for (size_t z = 0; z < tied_shared; z++) {
                    lp_idmap_put(concepts, &top_ids[z], NULL);
                    if (!lp_id_eq(&top_ids[z], &pp[z].id))
                        lp_idmap_put(concepts, &pp[z].id, NULL);
                }
                st->work.db_probes++;
                int ncsal = (int)lp_idmap_count(concepts);
                LpPostingStats *csal = lp_alloc((size_t)ncsal * sizeof *csal);
                posting_stats_of(st->pg, lp_idmap_keys(concepts), ncsal, NULL, NULL, csal);
                st->trips++;
                st->work.rows_scanned += (uint64_t)ncsal;
                if (ss->want_times && st->trace_out && ss->step == 0)
                    fprintf(st->trace_out, "[TIME] cand_salience(%zu)=%.1fms\n", tied_shared, (now() - t_cs0) * 1000.0);
                for (size_t z = 0; z < tied_shared; z++) {
                    size_t row = (size_t)lp_idmap_find(concepts, top_ids + z);
                    pp[z].meeting_df = csal[row].df;
                    if (!lp_id_eq(&pp[z].lexical_concept, &(lp_id){{0}})) {
                        size_t wrow = (size_t)lp_idmap_find(concepts, &pp[z].id);
                        pp[z].target_df = csal[wrow].df;
                    }
                }
                lp_idmap_free(concepts);
                lp_free(csal);
            }
        }

        lp_free(top_ids);
        if (ss->step > 0 && ss->n_basis > 0) {
            for (size_t z = 0; z < npre; z++) {
                if (pp[z].grounds <= 0) continue;
                double vz[LP_NOVELTY_DIM];
                if (lp_program_build_prop_novelty_vec(st, fd, &pp[z], vz)) {
                    double nov = lp_program_novelty_qr_residual(ss->basis_Q, ss->n_basis, vz);
                    const Cell *cxn = cell_find(fd, &pp[z].id);
                    int fresh_open_anc = cxn && !cxn->lateral_hop && bit_count_and(&cxn->direct_support, &ss->anchor_mask) > 0;
                    if (nov <= (fresh_open_anc ? fw->novelty_anchor : fw->novelty_floor)) pp[z].grounds = 0;
                    else if (!fresh_open_anc) pp[z].grounds = (int)((double)pp[z].grounds * (nov * nov) + 0.5);
                }
            }
        }

        lp_sort(pp, (size_t)np, sizeof(Prop), lp_program_elect);
        lp_idmap *uniq_pp = lp_idmap_new();
        int keep_n = 0;
        for (int z = 0; z < np; z++) {
            if (lp_program_is_lexical_tuple_id(st, hw, &pp[z].id)) {
                lp_idmap_put(ss->skipped, &pp[z].id, NULL);
                continue;
            }
            bool fresh = false;
            lp_idmap_put(uniq_pp, &pp[z].id, &fresh);
            if (!fresh) continue;
            pp[keep_n++] = pp[z];
        }
        lp_idmap_free(uniq_pp);
        np = keep_n;
        if (!np) {
            lp_free(pp); ss->pp = NULL; ss->np = 0;
            if (!ss->nemit && strncmp(ss->disposition, "abstained:", 10) != 0)
                ss->disposition = !envelope_hit(st) ? "abstained: no grounded answer in substrate" : ss->disposition;
            return 0;
        }
        if (fw->nearest < 0 && np > 1) {
            int tied_shape = 1;
            while (tied_shape < np && lp_program_tied_before(&pp[0], &pp[tied_shape], fw, FW_E_SHAPE))
                tied_shape++;
            if (tied_shape > 1) {
                lp_program_shape_proposals(st, pp, tied_shape);
                lp_sort(pp, (size_t)np, sizeof(Prop), lp_program_elect);
            }
        }
        if (st->trace_out && ss->step == 0) {
            int preview = np < 5 ? np : 5;
            fprintf(st->trace_out, "           candidates=%d showing=%d\n", np, preview);
            for (int dz = 0; dz < preview; dz++) {
                char id[33]; id_text(&pp[dz].id, id);
                fprintf(st->trace_out, "           cand %d: %s g=%d cont=%d agr=%d hds=%zu cooc=%ld wk=%ld conf=%.3f meeting_df=%lld f=%.5f inl=%d\n",
                        dz + 1, id, pp[dz].grounds, pp[dz].cont, pp[dz].agree, pp[dz].heads,
                        pp[dz].cooc, pp[dz].walk, pp[dz].conf, (long long)pp[dz].meeting_df, pp[dz].force, pp[dz].inlang);
            }
        }
    }
    ss->np = np;
    if (!pp[0].grounds && (ss->nemit == 0 || bit_count_and(&st->open, &st->open))) {
        lp_free(pp); ss->pp = NULL; ss->np = 0;
        if (!ss->nemit) ss->disposition = "abstained: what follows grounds nothing that is owed";
        return 0;
    }
    return 1;
}

int lp_stage_select(StepState *ss){
    State *st = ss->st;
    Firmware *fw = ss->fw_ptr;
    Prop *pp = ss->pp;
    int np = ss->np;

    /* Turn-level OODA pre-emission verification (governed by firmware `ooda N`):
     * Batch-check top candidate(s) against the 4-table substrate in 1 PK probe (~1 ms):
     *   1. Prior direct refutation: [cand, prompt] carries negative Glicko-2 standing
     *      (rating < LP_GLICKO_RATING) from user feedback, correction, or prior OODA rejection.
     *   2. Direct negate_relation contradiction: [via, neg_rel, cand] carries strictly
     *      higher Glicko-2 lower confidence than the candidate's supporting claim.
     * Contradicted candidates are rejected (logged to receipt + st->ooda_rejected);
     * if no grounded unrejected candidate remains, fail closed and abstain honestly. */
    uint8_t *ooda_bad = NULL;
    if (fw->ooda_rounds > 0 && np > 0 && st->pg && !envelope_hit(st) && require_probes(st, 1)) {
        int nchk = fw->ooda_rounds + 1;
        if (nchk > np) nchk = np;
        if (nchk > 16) nchk = 16;

        typedef struct { int cand_idx; int is_neg; lp_id id; } OodaCheck;
        OodaCheck *chks = NULL;
        size_t nchks = 0, ccap = 0;
        for (int k = 0; k < nchk; k++) {
            lp_id pr_pair[2] = { pp[k].id, st->prompt }, pr_claim;
            lp_id_compose(pr_pair, 2, &pr_claim);
            lp_reserve((void **)&chks, &ccap, nchks + 1, sizeof *chks);
            chks[nchks++] = (OodaCheck){ k, 0, pr_claim };

            const Cell *cx = (ss->fd && pp[k].kind != P_BOUND && pp[k].kind != P_COMPUTED)
                ? cell_find(ss->fd, &pp[k].id) : NULL;
            if (cx && !lp_id_eq(&cx->via, &(lp_id){{0}}) && !lp_id_eq(&cx->rel, &(lp_id){{0}}) &&
                !is_neg_rel(st, &cx->rel) && fw->nnegate_relation > 0) {
                for (int ni = 0; ni < fw->nnegate_relation; ni++) {
                    lp_id neg3[3] = { cx->via, fw->id.negate_relation[ni], pp[k].id }, nclaim;
                    lp_id_compose(neg3, 3, &nclaim);
                    lp_reserve((void **)&chks, &ccap, nchks + 1, sizeof *chks);
                    chks[nchks++] = (OodaCheck){ k, 1, nclaim };
                }
            }
        }
        if (nchks > 0) {
            lp_id *qids = lp_alloc(nchks * sizeof *qids);
            for (size_t i = 0; i < nchks; i++) qids[i] = chks[i].id;
            lp_rating *qrat = lp_alloc(nchks * sizeof *qrat);
            uint8_t *qhas = lp_zalloc(nchks);
            standings_of_ids(st->pg, qids, (int)nchks,
                             st->witness_scope, st->nwitness_scope, st->witness_scoped,
                             qrat, NULL, qhas);
            st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nchks;

            ooda_bad = lp_zalloc((size_t)np);
            int nrej_this_step = 0;
            lp_vec(size_t) rejected = {0};
            Ids render = {0};
            for (size_t i = 0; i < nchks; i++) {
                if (!qhas[i]) continue;
                int k = chks[i].cand_idx;
                if (ooda_bad[k]) continue;
                const char *reason = NULL;
                if (!chks[i].is_neg) {
                    if (qrat[i].rating < LP_GLICKO_RATING)
                        reason = "refuted by negative substrate standing on [candidate, prompt]";
                } else {
                    if (qrat[i].rating > LP_GLICKO_RATING &&
                        lp_confidence(&qrat[i], fw->k) > pp[k].conf)
                        reason = "contradicted by higher-standing negate_relation claim";
                }
                if (reason && nrej_this_step < fw->ooda_rounds) {
                    ooda_bad[k] = 1;
                    nrej_this_step++;
                    lp_push(&st->ooda_rejected, pp[k].id);
                    lp_push(&rejected, k);
                    if (pp[k].kind != P_BOUND && pp[k].kind != P_COMPUTED)
                        lp_push(&render, pp[k].id);
                    if (ss->req && ss->req->receipt_out) {
                        char ch_c[33], ch_r[33];
                        lp_id_hex(&pp[k].id, ch_c); lp_id_hex(&chks[i].id, ch_r);
                        fprintf(ss->req->receipt_out,
                                "{\"event\":\"ooda_reject\",\"step\":%d,\"candidate\":\"%s\",\"refuting_claim\":\"%s\",\"rating\":%.2f,\"reason\":\"%s\"}\n",
                                ss->step + 1, ch_c, ch_r, qrat[i].rating, reason);
                    }
                    if (st->trace_out) {
                        char ch_c[33]; lp_id_hex(&pp[k].id, ch_c);
                        fprintf(st->trace_out, "OODA       rejected candidate %s (rating=%.1f, %s)\n",
                                ch_c, qrat[i].rating, reason);
                    }
                }
            }
            if (st->rd && render.n) reader_prefetch(st->rd,render.v,render.n,0);
            for (size_t j = 0; j < rejected.n; j++) {
                size_t k = rejected.v[j];
                char *rtxt = NULL;
                if (pp[k].kind == P_BOUND || pp[k].kind == P_COMPUTED) {
                    if (ss->projection && ss->projection->prior_answer)
                        rtxt = strdup(ss->projection->prior_answer);
                } else if (st->rd) {
                    rtxt = reader_text(st->rd, &pp[k].id, 0);
                }
                st->ooda_rejected_text = xrealloc(st->ooda_rejected_text,
                    (st->ooda_rejected_text_n + 1) * sizeof *st->ooda_rejected_text);
                st->ooda_rejected_text[st->ooda_rejected_text_n++] = rtxt;
            }
            lp_vec_free(&render); lp_vec_free(&rejected);
            lp_free(qhas); lp_free(qrat); lp_free(qids);
        }
        lp_free(chks);
    }

    int first_ok = -1;
    for (int z = 0; z < np; z++) {
        if (!ooda_bad || !ooda_bad[z]) { first_ok = z; break; }
    }
    if (first_ok < 0 || (!pp[first_ok].grounds && (ss->nemit == 0 || bit_count_and(&st->open, &st->open)))) {
        lp_free(ooda_bad); lp_free(pp); ss->pp = NULL; ss->np = 0;
        if (!ss->nemit) ss->disposition = "abstained: candidate refuted by substrate evidence";
        return 0;
    }

    int *tied = lp_alloc((size_t)np * sizeof *tied);
    int nt = 0;
    for (int z = first_ok; z < np; z++) {
        if (ooda_bad && ooda_bad[z]) continue;
        if (z == first_ok || lp_program_cannot_tell(&pp[first_ok], &pp[z], fw)) tied[nt++] = z;
    }
    int pick = first_ok;
    if (nt > 1) {
        if (fw->tie == FW_TIE_DRAW) pick = tied[(int)(draw(st, 0x5e1ec7u, (uint32_t)ss->step, 0) * nt)];
        else if (fw->tie == FW_TIE_ASK && !ss->nemit) {
            reader_want(st->rd, &pp[tied[0]].id);
            reader_want(st->rd, &pp[tied[1]].id);
            char *t0 = reader_text(st->rd, &pp[tied[0]].id, 0);
            char *t1 = reader_text(st->rd, &pp[tied[1]].id, 0);
            const char *ask = fw->ask_tie;
            size_t capacity = strlen(ask) + strlen(t0) + strlen(t1) + 4;
            char *askbuf = xrealloc(NULL, capacity);
            snprintf(askbuf, capacity, ask, t0, t1);
            free(t0); free(t1); lp_free(ooda_bad); lp_free(tied); lp_free(pp); ss->pp = NULL; ss->np = 0;
            if (envelope_hit(st)) { free(askbuf); return 0; }
            lp_program_append_out(&ss->out_buf, &ss->outn, askbuf, 0, fw->combine_clauses);
            free(askbuf);
            ss->disposition = "ambiguous: proposals the evidence cannot tell apart, and the firmware asks";
            return 0;
        }
    }
    ss->sel = pp[pick];
    ss->nt = nt;
    lp_free(ooda_bad); lp_free(tied); lp_free(pp); ss->pp = NULL; ss->np = 0;
    return 1;
}

