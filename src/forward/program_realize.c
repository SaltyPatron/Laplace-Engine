#include "program_stages.h"
#include "program_evidence.h"
#include "program_endpoints.h"
#include <limits.h>
#include <unicode/uchar.h>

#define receipt_step lp_program_receipt_step
#define receipt_witnessed lp_program_receipt_witnessed
#define receipt_unwitnessed lp_program_receipt_unwitnessed
/* The canonical word and its proof stay unchanged. Sentence casing and
 * stripping example-link markup apply only to the final display bytes. */
static char *polar_display(State *st,char *word,size_t *length,lp_id explanation){
    size_t at=0;
    uint32_t cp;
    if (!lp_utf8_next((const uint8_t *)word,*length,&at,&cp)) return word;
    char *example=missing(explanation) ? NULL : reader_text(st->rd,&explanation,0);
    size_t n=*length+(example ? strlen(example) : 0)+sizeof(" ()")+4;
    char *display=lp_alloc(n);
    size_t used=lp_utf8_put((uint32_t)u_totitle((UChar32)cp),(uint8_t *)display);
    memcpy(display+used,word+at,*length-at);
    used+=*length-at;
    if (example && *example){
        display[used++]=' ';
        display[used++]='(';
        for (const char *p=example;*p;p++){
            if ((*p=='[' || *p==']') && p[1]==*p){ p++; continue; }
            display[used++]=*p;
        }
        display[used++]=')';
    }
    display[used]=0;
    *length=used;
    free(word); free(example);
    return display;
}

int lp_stage_realize(StepState *ss){
    State *st = ss->st;
    const LpForwardRequest *req = ss->req;
    Field *fd = ss->fd;
    const lp_highway *hw = ss->hw;
    Firmware *fw = ss->fw_ptr;
    Prop sel = ss->sel;

    lp_id realize_id = sel.id;
    int local_value = sel.kind == P_BOUND || sel.kind == P_COMPUTED;
    if (!local_value) {
        lp_id rparts[3];
        size_t rnp = reader_parts(st->rd, &sel.id, NULL, 0);
        if (rnp == 2 || rnp == 3) reader_parts(st->rd, &sel.id, rparts, rnp);
        /* A Tier-1 word composed solely of Unicode scalar codepoints (e.g.
         * "Au", "Cu", "ox", "dog") is never a language/bank-tagged tuple. */
        int all_cp = (rnp == 2 || rnp == 3);
        for (size_t k = 0; k < rnp && all_cp; k++)
            if (lp_tier0_codepoint(T0, &rparts[k]) < 0) all_cp = 0;
        int rl0 = 0, rl1 = 0; uint32_t rs0 = 0, rs1 = 0;
        int head_is_tag = hw && (rnp == 2 || rnp == 3) && !all_cp && (lp_highway_bank_of(hw, &rparts[0], NULL) || lp_reading_of(hw, &rparts[0], &rl0, &rs0));
        if (rnp == 2 && !all_cp && !head_is_tag) {
            int tail_is_tag = hw && (lp_highway_bank_of(hw, &rparts[1], NULL) || lp_reading_of(hw, &rparts[1], &rl1, &rs1));
            if (tail_is_tag) realize_id = rparts[0];
        } else if (rnp == 3 && !all_cp && !head_is_tag && hw) {
            int mid_is_lang = lp_reading_of(hw, &rparts[1], &rl1, &rs1) && !strcmp(hw->list[rl1].name, "language");
            int tail_is_bank = lp_highway_bank_of(hw, &rparts[2], NULL) != NULL;
            if (mid_is_lang && tail_is_bank) realize_id = rparts[0];
        }
    }
    int unlocalized_catalog_id = 0;
    if (!local_value && !sel.inlang && fw->nlabel_predicate > 0 &&
        st->pg && st->rd && !envelope_hit(st) && require_probes(st, 1)) {
        /* REALIZE catalog handles into human language: if the selected entity is
         * a catalog identifier carrying attested [X, label, [lang, surf]] claims
         * (e.g. Wikidata Q-IDs arriving directly at layer 0), render its surface
         * in the prompt's language (so prompt echoes like Q981528 -> "Alice" are
         * caught cleanly and raw opaque IDs never leak to output). */
        EndpointRows lrows = read_filtered_endpoints(st, &realize_id, 1, &fw->id.label_rel[0], 1);
        Ids tpre = {0}, pts = {0};
        lp_id *tups = NULL; double *tconf = NULL; size_t ntup = 0, tcap = 0;
        for (int r = 0; r < lrows.n; r++) {
            if (!lrows.rows[r].claim || !lrows.rows[r].stood) continue;
            path_into(&pts, endpoint_path(&lrows.rows[r]));
            if (pts.n != 3 || !lp_id_eq(&pts.v[0], &realize_id) || !lp_id_eq(&pts.v[1], &fw->id.label_rel[0])) continue;
            double lc = lp_confidence(&lrows.rows[r].r, fw->k);
            if (!(lc > 0.0)) continue;
            if (ntup + 1 > tcap) {
                size_t nc = tcap ? tcap * 2 : 16;
                tups = lp_realloc(tups, nc * sizeof *tups);
                tconf = lp_realloc(tconf, nc * sizeof *tconf);
                tcap = nc;
            }
            tups[ntup] = pts.v[2];
            tconf[ntup] = lc;
            ntup++;
            lp_push(&tpre, pts.v[2]);
        }
        lp_vec_free(&pts);
        if (tpre.n > 0) {
            uint64_t r0 = reader_trips(st->rd);
            reader_prefetch_direct(st->rd, tpre.v, tpre.n);
            uint64_t rt = reader_trips(st->rd) - r0;
            st->trips += rt; st->work.db_probes += rt;
        }
        lp_vec_free(&tpre);
        const lp_list *lang_list = hw ? lp_highway_list(hw, "language") : NULL;
        int has_lang_label = 0, any_label_echo = 0, best_lrank = INT_MAX;
        double best_lc = -1.0;
        lp_id best_surf = {{0}};
        for (size_t t = 0; t < ntup; t++) {
            lp_id pair[2];
            if (reader_parts(st->rd, &tups[t], pair, 2) != 2) continue;
            int lang_idx = -1;
            if (lang_list) {
                if (lp_highway_slot(hw, lang_list, &pair[0]) >= 0) lang_idx = 0;
                else if (lp_highway_slot(hw, lang_list, &pair[1]) >= 0) lang_idx = 1;
                else continue;
            }
            has_lang_label = 1;
            int surf_idx = (lang_idx >= 0) ? (1 - lang_idx) : 1;
            if (lang_idx >= 0 && lp_idmap_find(st->occurrence_keys, &pair[surf_idx]) >= 0) any_label_echo = 1;
            int lrank = -1;
            for (int y = 0; y < st->nlang; y++) {
                if (lang_idx >= 0) {
                    if (lp_id_eq(&pair[lang_idx], &st->lang[y])) { lrank = y; break; }
                } else if (lp_id_eq(&pair[0], &st->lang[y])) {
                    lrank = y; surf_idx = 1; break;
                } else if (lp_id_eq(&pair[1], &st->lang[y])) {
                    lrank = y; surf_idx = 0; break;
                }
            }
            if (lrank >= 0 && (lrank < best_lrank || (lrank == best_lrank && tconf[t] > best_lc))) {
                best_lrank = lrank;
                best_lc = tconf[t];
                best_surf = pair[surf_idx];
            }
        }
        if (best_lrank < INT_MAX && !lp_id_eq(&best_surf, &(lp_id){{0}})) {
            realize_id = best_surf;
        } else if (has_lang_label && (st->nlang > 0 || any_label_echo)) {
            unlocalized_catalog_id = 1;
        }
        lp_free(tups); lp_free(tconf);
        release_endpoint_rows(&lrows);
    }
    char *tx = NULL;
    size_t tl = 0;
    if (local_value) {
        int i = sel.occ;
        if (ss->projection->prior_stored) {
            lp_id checked;
            tx = reader_full_text(st->rd, &realize_id, &tl);
            if (tx && (!lp_text_id(st->c, tx, tl, &checked) || !lp_id_eq(&realize_id, &checked))) {
                free(tx); tx = NULL;
            }
        } else if (ss->projection->prior_answer) {
            lp_id checked;
            tl = ss->projection->prior_length;
            if (lp_text_id(st->c, ss->projection->prior_answer, tl, &checked) && lp_id_eq(&realize_id, &checked)) {
                tx = ss->projection->prior_answer;
                ss->projection->prior_answer = NULL;
            }
        } else if (i >= 0 && i < st->nocc && req->prompt_text && st->occ_len[i] &&
            st->occ_off[i] < req->prompt_len && st->occ_len[i] <= req->prompt_len - st->occ_off[i] &&
            lp_id_eq(&realize_id, &st->occ[i])) {
            const char *bytes = (const char *)req->prompt_text + st->occ_off[i];
            lp_id checked;
            tl = st->occ_len[i];
            if (lp_text_id(st->c, bytes, tl, &checked) && lp_id_eq(&checked, &realize_id)) {
                tx = malloc(tl + 1);
                memcpy(tx, bytes, tl);
                tx[tl] = 0;
            }
        }
        if (!tx) {
            ss->disposition = "abstained: bound occurrence failed identity verification";
            return 0;
        }
    } else if (!unlocalized_catalog_id) {
        reader_want(st->rd, &realize_id);
        tx = reader_text(st->rd, &realize_id, 0);
        tl = tx ? strlen(tx) : 0;
    }
    int all_ws = (!local_value && tx && tl > 0);
    if (all_ws) {
        for (size_t wp = 0; wp < tl; ) {
            uint32_t wcp = 0;
            if (!lp_utf8_next((const uint8_t *)tx, tl, &wp, &wcp)) { all_ws = 0; break; }
            if (!u_isUWhiteSpace((UChar32)wcp)) { all_ws = 0; break; }
        }
    }
    int echo_skip = unlocalized_catalog_id || (all_ws && sel.kind != P_FOLLOW) ||
                    (!local_value && lp_program_is_prompt_echo(req->prompt_text, req->prompt_len, tx, tl, sel.kind == P_FOLLOW));
    if (!echo_skip && sel.kind != P_COMPUTED && !(local_value && ss->projection->attested_surface) &&
        lp_program_is_lexical_tuple_id(st, hw, &sel.id)) echo_skip = 1;
    if (!echo_skip && lp_program_is_raw_uri_artifact(tx, tl, req->prompt_text, req->prompt_len)) echo_skip = 1;
    if (echo_skip) {
        free(tx);
        if (local_value) {
            ss->disposition = "abstained: the bound participant is ineligible for realization";
            return 0;
        }
        bool fresh;
        lp_idmap_put(ss->skipped, &sel.id, &fresh);
        if (fresh) ss->step--;
        return 2;
    }
    int polar=sel.kind==P_COMPUTED && !missing(ss->projection->polar_lexical_claim);
    if (polar) tx=polar_display(st,tx,&tl,ss->projection->polar_explanation);
    if (ss->nemit > 0 && fw->combine_clauses && sel.kind == P_CHAIN && tx && tl > 0) {
        const Cell *cx = cell_find(fd, &sel.id);
        int via_l = 0; uint32_t via_s = 0;
        if (cx && cx->has_r && !is_gloss_rel(st, &cx->rel) && !is_lexical_sense_rel(st, &cx->rel) &&
            !lp_id_eq(&cx->via, &st->prompt) && !lp_id_eq(&cx->via, &cx->rel) &&
            !(hw && (lp_highway_bank_of(hw, &cx->via, NULL) || lp_reading_of(hw, &cx->via, &via_l, &via_s))) &&
            lp_program_is_realizable_id(st, hw, &cx->rel) &&
            !lp_program_is_lexical_tuple_id(st, hw, &cx->rel) &&
            !lp_program_is_lexical_tuple_id(st, hw, &cx->via)) {
            reader_want(st->rd, &cx->via);
            reader_want(st->rd, &cx->rel);
            char *via_tx = reader_text(st->rd, &cx->via, 0);
            char *rel_tx = reader_text(st->rd, &cx->rel, 0);
            size_t capacity = strlen(via_tx) + strlen(rel_tx) + strlen(tx) + sizeof(" (): ");
            char *clause = xrealloc(NULL, capacity);
            if (lp_program_format_claim_clause(via_tx, rel_tx, tx, clause, capacity)) {
                free(tx);
                tx = clause;
            } else free(clause);
            free(via_tx);
            free(rel_tx);
        }
    }
    if (envelope_hit(st)) { free(tx); return 0; }
    size_t at = ss->outn;
    lp_program_append_out(&ss->out_buf, &ss->outn, tx, sel.kind == P_FOLLOW, fw->combine_clauses);
    const char *skind = sel.kind == P_COMPUTED ? "computed" : sel.kind == P_BOUND ? "bound" : sel.kind == P_FOLLOW ? "follows" : sel.kind == P_SHAPE ? "like" : "answers";
    if (st->trace_out) fprintf(st->trace_out, "STEP %-3d   %s \"%s\"   grounds %.2f, continuity %d, confidence %.3f\n",
                               ss->step + 1, skind, tx, sel.grounds / 1000.0, sel.cont, sel.conf);
    const Cell *scx = local_value ? NULL : cell_find(fd, &sel.id);
    lp_id attribution = sel.kind == P_CHAIN ? lp_answer_attribution(scx, sel.chain_claim) : (lp_id){{0}};
    if (polar) attribution=sel.chain_claim;
    if (req->receipt_out) {
        const lp_id *claim = lp_id_eq(&attribution, &(lp_id){{0}}) ? NULL : &attribution;
        receipt_step(req->receipt_out, st, ss->step + 1, skind, &sel, claim, &attribution, scx, ss->out_buf + at);
    }
    if (req->on_step)
        lp_push(&ss->pending, ((PendingStep){at, ss->outn, skind, sel.cont, sel.grounds / 1000.0, sel.conf}));
    free(tx);

    ss->conf_sum += sel.conf;
    lp_push(&st->emitted_claims, attribution);
    lp_id binding = scx && lp_id_eq(&attribution, &scx->evidence) ? scx->binding_claim : (lp_id){{0}};
    if (polar) binding=ss->projection->polar_lexical_claim;
    lp_push(&st->binding_claims, binding);
    lp_push(&st->emitted, sel.id);
    ss->nemit++;
    if (lp_program_content_id(&sel.id)) ss->emitted_content++;
    ss->ordered_first = lp_verified_follow(&sel) ? st->ntraj - sel.cont : -1;
    lp_push(&st->traj, sel.id);
    st->ntraj++;
    pass_add(st, &sel.id);
    {
        double v_sel[LP_NOVELTY_DIM];
        if (lp_program_build_prop_novelty_vec(st, fd, &sel, v_sel))
            lp_program_novelty_qr_append(ss->basis_raw, ss->basis_Q, &ss->n_basis, v_sel);
    }
    ss->n_sel_sub = st->rd && sel.kind != P_COMPUTED ? reader_parts(st->rd, &sel.id, NULL, 0) : 0;
    lp_vec_reserve(&st->emitted_parts, ss->n_sel_sub);
    ss->sel_sub = st->emitted_parts.v;
    if (ss->n_sel_sub) ss->n_sel_sub = reader_parts(st->rd, &sel.id, ss->sel_sub, ss->n_sel_sub);
    for (size_t sk = 0; sk < ss->n_sel_sub; sk++)
        if (lp_tier0_codepoint(T0, &ss->sel_sub[sk]) < 0) pass_add(st, &ss->sel_sub[sk]);
    st->work.tokens_out = (uint32_t)ss->nemit;

    int stopped = 0;
    for (int s = 0; s < req->nstop_sequences && !stopped; s++) {
        const char *stseq = req->stop_sequences[s];
        if (!stseq || !*stseq) continue;
        char *hit = strstr(ss->out_buf, stseq);
        if (hit) { *hit = 0; ss->outn = (size_t)(hit - ss->out_buf); stopped = 1; }
    }
    int curated_hit = 0;
    if (!stopped && ss->step == 0 && ss->nt == 1 && fw->fact <= 1.0 && st->pg &&
        !lp_id_eq(&attribution, &(lp_id){{0}}) && require_probes(st, 1)) {
        Args fact = {0};
        arg_ids(&fact, &attribution, 1);
        if (st->witness_scoped) arg_ids(&fact, st->witness_scope, (size_t)st->nwitness_scope);
        else arg_null(&fact);
        PGresult *votes = call_st(st, LP_SQL_FACT_TESTIMONY, &fact);
        for (int aj = 0; aj < PQntuples(votes) && !curated_hit; aj++) {
            if (col_f64(votes, aj, 2) < fw->fact) continue;
            double games = col_f64(votes, aj, 0);
            if (games > 0.0 && col_f64(votes, aj, 1) / games <= 0.5) continue;
            curated_hit = 1;
        }
        PQclear(votes); args_free(&fact);
    }

    Bits open_before = st->open;
    Bits discharged = sel.by[CH_STRAND];
    if (sel.kind == P_CHAIN && scx && (lp_id_eq(&attribution, &scx->evidence) ||
        (lp_id_eq(&sel.chain_claim, &(lp_id){{0}}) && lp_ordered_evidence(scx, scx->evidence)))) {
        discharged = scx->evidence_support;
        bit_intersect(st->pool, &discharged, &scx->direct_support);
    } else if (sel.kind == P_FOLLOW) {
        discharged = lp_follow_positions(st, st->ntraj - 1, sel.cont);
    }
    if (ss->coord_single_clause) bit_intersect(st->pool, &discharged, &ss->clause_operands);
    bit_clear(st->pool, &st->open, &discharged);

    double rem = lp_obligation_mass(st, &st->open, &st->open);
    ss->rem_operand_anchors = st->open;
    const Bits *anchor_ref = (ss->prompt_was_coordinated || bit_any(&ss->init_operand_mask))
        ? &ss->init_operand_mask : &ss->anchor_mask;
    bit_intersect(st->pool, &ss->rem_operand_anchors, anchor_ref);
    ss->open_anchors = bit_count_and(&ss->rem_operand_anchors, &ss->rem_operand_anchors);
    if (req->receipt_out)
        lp_program_receipt_obligations(req->receipt_out, ss->step + 1, st, &open_before,
                                       &ss->anchor_mask, &ss->content_mask, scx, &sel,
                                       ss->coord_single_clause, curated_hit, rem, ss->owed0);
    ss->answer_ready = lp_program_should_stop_enough(0, bit_any(&ss->anchor_mask), rem, ss->owed0, fw->enough, ss->open_anchors);
    if (ss->answer_ready && sel.kind != P_BOUND && sel.kind != P_COMPUTED && lp_has_open_adv_interrogative(st, hw)) {
        /* An open adverbial interrogative (witnessed [w, PronType=Int] + UPOS:ADV)
         * is satisfied only when an attested predicate claim (scx->evidence_predicate)
         * grounded the same simple clause with no intervening CCONJ or scope_stop
         * (so "When was Anatoly Karpov born?" completes on [Q131674, P569, +1951-05-23],
         * while "What is the capital of France and why?" and "Why does ice float on water?"
         * keep their adverbial obligation open, #188 / #189). */
        int adv_satisfied = 0;
        if (sel.kind == P_CHAIN && scx && scx->evidence_predicate && bit_any(&discharged)) {
            const lp_bank *upos_bank = hw ? lp_highway_bank(hw, "upos") : NULL;
            const lp_tier0_record *adv_rec = (upos_bank && upos_bank->list)
                ? lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_ADV) : NULL;
            const lp_tier0_record *cconj_rec = (upos_bank && upos_bank->list)
                ? lp_highway_at(hw, upos_bank->list, LP_UPOS_SLOT_CCONJ) : NULL;
            adv_satisfied = 1;
            for (int i = 0; i < st->nocc && adv_satisfied; i++) {
                if (!st->composed[i] || !bit_test(&st->open, i) || !st->occ_interrogative || !st->occ_interrogative[i])
                    continue;
                int is_adv = adv_rec && lp_id_eq(&st->role_read[i], &adv_rec->id);
                if (!is_adv) continue;
                int same_clause_grounded = 0;
                for (int j = 0; j < st->nocc && !same_clause_grounded; j++) {
                    if (!bit_test(&discharged, j) || st->sentence[j] != st->sentence[i]) continue;
                    int lo = i < j ? i : j, hi = i < j ? j : i;
                    int separated = 0;
                    for (int k = lo + 1; k < hi && !separated; k++) {
                        if (cconj_rec && st->composed[k] && lp_id_eq(&st->role_read[k], &cconj_rec->id))
                            separated = 1;
                        for (int s = 0; s < fw->nscope_stop && !separated; s++)
                            if (lp_id_eq(&st->occ[k], &fw->id.scope_stop[s])) separated = 1;
                    }
                    if (!separated) same_clause_grounded = 1;
                }
                if (!same_clause_grounded) adv_satisfied = 0;
            }
        }
        if (!adv_satisfied) ss->answer_ready = 0;
    }
    if (sel.kind == P_FOLLOW && !ss->emitted_content) ss->answer_ready = 0;
    if (stopped) { ss->disposition = "stopped: stop sequence reached"; return 0; }
    if (sel.kind == P_COMPUTED) {
        ss->disposition = ss->answer_ready ? "complete: computed under witnessed operations" :
            "abstained: operation left required obligations open";
        return 0;
    }
    if (sel.kind == P_BOUND) {
        ss->disposition = ss->answer_ready
            ? "complete: projected the requested participant from an attested construction"
            : "abstained: participant binding left required obligations open";
        return 0;
    }
    if (ss->answer_ready && curated_hit) {
        ss->disposition = "complete: curated fact at firmware trust threshold";
        return 0;
    }
    if (ss->answer_ready) {
        ss->disposition = bit_any(&st->open)
            ? "complete: what is still owed is within what the firmware leaves open"
            : "complete: every obligation is grounded";
        int follow_stop = 0;
        if (sel.kind == P_FOLLOW && ss->emitted_content) {
            for (int s = 0; s < fw->nscope_stop && !follow_stop; s++)
                if (lp_id_eq(&sel.id, &fw->id.scope_stop[s])) follow_stop = 1;
            if (!follow_stop && ss->nemit >= 16) follow_stop = 1;
        }
        if (sel.kind != P_FOLLOW || follow_stop || (!fw->combine_clauses && !bit_any(&st->open))) return 0;
    }

    if (ss->open_anchors > 0) {
        ss->open_in_fd = lp_open_anchors_covered_in_field(st, fd, hw, &ss->rem_operand_anchors, st->emitted.v, ss->nemit, ss->skipped);
    } else if (ss->owed0 > 0.0 && bit_any(&st->open)) {
        double cov_mass = lp_open_mass_covered_in_field(st, fd, hw, &st->open, st->emitted.v, ss->nemit, ss->skipped);
        double rem_after = rem > cov_mass ? rem - cov_mass : 0.0;
        ss->open_in_fd = (cov_mass > 0.0) && (rem_after / ss->owed0 <= fw->enough);
    } else {
        ss->open_in_fd = 0;
    }
    ss->step_in_memory_frontier = ss->open_in_fd;
    return 1;
}

int lp_stage_recouple_pending(const StepState *ss){
    return !ss->open_in_fd && ss->step + 1 < ss->budget && !envelope_hit(ss->st) &&
           bit_count_and(&ss->st->open, &ss->st->open) > 0;
}

void lp_stage_recouple(StepState *ss){
    State *st = ss->st;
    Field *fd = ss->fd;
    lp_idmap *keys = lp_idmap_new();
    lp_idmap_put(keys, &ss->sel.id, NULL);
    for (size_t sk = 0; sk < ss->n_sel_sub; sk++) {
        if (lp_tier0_codepoint(T0, &ss->sel_sub[sk]) < 0) lp_idmap_put(keys, &ss->sel_sub[sk], NULL);
    }
    size_t nrk = lp_idmap_count(keys);
    int before_n = fd->n;
    for (size_t at = 0; at < nrk;) {
        size_t len = nrk - at;
        if (len > DB_ID_WINDOW) len = DB_ID_WINDOW;
        if (!require_probes(st, 1)) break;
        int *rocc = lp_alloc(len * sizeof *rocc);
        for (size_t j = 0; j < len; j++) rocc[j] = -2;
        couple(st, fd, lp_idmap_keys(keys) + at, (int)len, rocc, R_DISCOURSE, NULL, 0);
        lp_free(rocc);
        at += len;
    }
    lp_idmap_free(keys);
    lp_spectral_field_build(st, fd);
    if (ss->planner && ss->internal && !envelope_hit(st)) {
        lp_program_planner_reenter(ss->internal, ss->planner, ss->want_times);
        ss->nambig = ss->planner->nambig;
        ss->ncentre = ss->planner->ncentre;
    }
    if (st->trace_out)
        fprintf(st->trace_out, "RECOUPLE   step %d -> frontier %d (%+d)\n", ss->step + 1, fd->n, fd->n - before_n);
}

int lp_stage_witness(WitnessState *ws){
    State *st = ws->st;
    const LpForwardRequest *req = ws->req;
    LpForwardResult *out = ws->out;
    if (st->work.truncated) {
        if (st->trace_out) fprintf(st->trace_out, "WITNESS    incomplete turn, nothing admitted\n");
        receipt_unwitnessed(req->receipt_out, NULL, 0, ws->disposition);
        return 0;
    }
    if (out->ring2_tainted) {
        const char *why = "ring-2 tainted derivation: read-only realization, nothing witnessed";
        if (st->trace_out) fprintf(st->trace_out, "WITNESS    %s\n", why);
        receipt_unwitnessed(req->receipt_out, NULL, 0, why);
        return 0;
    }
    LoadStats ls = {0};
    lp_id turn = {0};
    if (!req->read_only && lp_program_publish_turn(ws, &ls, &turn)) return 1;
    if (!req->read_only && ws->outn) {
        st->admitted = ls.ent_rows;
        out->response_id = ws->resp.id;
        out->turn_id = turn;
        lp_program_history_admit(st, req, ws->resp.id, ws->out_buf, ws->outn);
        if (st->trace_out) {
            char ti[33]; lp_id_hex(&turn, ti);
            fprintf(st->trace_out, "WITNESS    turn %s, at %d in the session: %llu entities new, the user's [session, turn] and %s's [response, prompt]\n",
                    ti, ws->ordinal, (unsigned long long)ls.ent_rows, ws->responder);
        }
        receipt_witnessed(req->receipt_out, &turn, &ws->resp.id, ws->ordinal, (unsigned long long)ls.ent_rows);
    } else if (!req->read_only) {
        st->admitted = ls.ent_rows;
        out->turn_id = turn;
        lp_program_history_admit(st, req, (lp_id){{0}}, NULL, 0);
        if (st->trace_out) {
            char ti[33]; lp_id_hex(&turn, ti);
            fprintf(st->trace_out, "WITNESS    prompt turn %s, at %d in the session: %llu entities new\n",
                    ti, ws->ordinal, (unsigned long long)ls.ent_rows);
        }
        receipt_witnessed(req->receipt_out, &turn, NULL, ws->ordinal, (unsigned long long)ls.ent_rows);
    } else if (st->trace_out || req->receipt_out) {
        const char *why = req->read_only ? "a read: nothing is witnessed" : "nothing emitted: nothing to witness";
        if (st->trace_out) fprintf(st->trace_out, "WITNESS    %s\n", why);
        receipt_unwitnessed(req->receipt_out, NULL, 0, why);
    }
    return 0;
}
