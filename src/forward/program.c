/* The forward program: one stateful program answers a turn of a session (Sequence: Forward, Sessions). */
#include "internal_firmware.h"
#include "program_evidence.h"
#include "ooda.h"
#include "chess/chess_ooda.h"

int lp_program_cli_times = 0;

static const char *RK[R_KINDS] = { "strand", "follows", "discourse", "reached", "containment", "a later layer" };

#define session_handle lp_program_session_handle
#define session_turns lp_program_session_turns
#define turn_witness lp_program_turn_witness
#define receipt_resolve lp_program_receipt_resolve
#define receipt_step lp_program_receipt_step
#define receipt_realize lp_program_receipt_realize
#define receipt_witnessed lp_program_receipt_witnessed
#define receipt_unwitnessed lp_program_receipt_unwitnessed
#define compute_program_id lp_program_compute_program_id

/* Extract positive operand anchors (excluding a clause-initial imperative framing VERB when >= 2 nominal anchors follow in coordination). */
static int build_operand_anchor_mask(const State *st, const lp_highway *hw, const Bits *within, double mean_r, Bits *out_mask, int *first_out, int *last_out){
    memset(out_mask, 0, sizeof *out_mask);
    int *idxs = lp_alloc((size_t)st->nocc * sizeof *idxs), n = 0;
    double max_r = 0.0;
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i] || st->polarity[i] < 0) continue;
        if (within && !bit_test(within, i)) continue;
        if (!lp_is_anchor_occ(st, i, mean_r)) continue;
        idxs[n++] = i;
        if (st->role[i] > max_r) max_r = st->role[i];
    }
    int start = 0;
    if (n >= 3 && idxs[0] == 0 && st->role[0] + 1e-9 < max_r) {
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
static int open_anchors_covered_in_field(const State *st, const Field *fd, const lp_highway *hw, const Bits *open_ops,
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

static int allow_reader_probe(void *context){ return require_probes((State *)context,1); }

/* The diagnostic receipt sees tentative steps. Client callbacks see only
 * committed output. Offsets survive reallocations of the text buffer. */
typedef struct {
    size_t begin, end;
    const char *kind;
    int continuity;
    double grounds, confidence;
} PendingStep;

static int lp_forward_execute_impl(const LpForwardRequest *req, LpForwardResult *out, Firmware *fw_ptr){
    #define fw (*fw_ptr)
    int is_ooda = !req->in_ooda_probe &&
                  (req->code_path != NULL || req->code_text != NULL || req->verify_cmd != NULL || req->ooda_rounds > 0);
    if (!is_ooda && (!req->prompt_text || !req->prompt_len)) return 2;
    memset(out, 0, sizeof *out);
    double T = now();
    if (req->temperature >= 0.0) fw.top_within = req->temperature;
    int max_emit_eff = req->max_emit > 0 ? req->max_emit : fw.emit;
    if (max_emit_eff <= 0 && !is_ooda) {
        snprintf(out->error, sizeof out->error, "turn: expected a positive firmware emission count");
        out->exit_code = 2; return 2;
    }
    if (req->envelope && req->envelope->max_tokens_out > 0 && max_emit_eff > 0 && req->envelope->max_tokens_out < (uint32_t)max_emit_eff)
        max_emit_eff = (int)req->envelope->max_tokens_out;
    /* Leave firmware traversal intact. A caller's smaller resource envelope
     * is checked when a route needs the next crossing, never as a reason
     * to declare a shallower search sufficient. */

    char err[512] = "";
    int fwrc = firmware_ids_checked(&fw, err, sizeof err);
    if (fwrc) { snprintf(out->error, sizeof out->error, "%s", err); out->exit_code = fwrc; return fwrc; }
    out->firmware_id = fw.id.image_id;
    refuse_named(&fw);
    lp_program_set_elect_ctx(&fw);

    if (!req->in_ooda_probe && lp_chess_ooda_try_turn(req, fw_ptr, out)) {
        return out->exit_code;
    }

    if (is_ooda) {
        char *prompt_copy = NULL;
        if (req->prompt_text && req->prompt_len > 0) {
            prompt_copy = malloc(req->prompt_len + 1);
            memcpy(prompt_copy, req->prompt_text, req->prompt_len);
            prompt_copy[req->prompt_len] = 0;
        }
        int eff_rounds = req->ooda_rounds > 0 ? req->ooda_rounds : (fw.ooda_rounds > 0 ? fw.ooda_rounds : 1);
        #undef fw
        LpOodaRequest oreq = {
            .conninfo = req->conninfo, .pg = req->pg, .fw = fw_ptr, .prompt = prompt_copy,
            .code_path = req->code_path, .code_text = req->code_text, .code_len = req->code_len,
            .lang = req->code_lang, .verify_cmd = req->verify_cmd, .session = req->session,
            .user = req->user, .max_rounds = eff_rounds, .write_file = req->write_file, .read_only = req->read_only
        };
        LpOodaResult ores = { 0 };
        int orc = lp_ooda_run(&oreq, &ores);
        free(prompt_copy);

        out->ooda_verified = ores.verified;
        out->ooda_unverified = ores.unverified_by_toolchain;
        out->ooda_rounds_run = ores.rounds_run;
        out->prompt_id = ores.source_id;
        out->response_id = ores.patched_id;
        out->culprit_id = ores.culprit_id;
        out->culprit_contrast = ores.culprit_contrast;
        out->patched_code = ores.patched_code;
        out->patched_len = ores.patched_len;
        ores.patched_code = NULL;
        out->text = ores.verifier_log ? ores.verifier_log : strdup(ores.disposition);
        out->text_len = out->text ? strlen(out->text) : 0;
        ores.verifier_log = NULL;
        snprintf(out->disposition, sizeof out->disposition, "%s", ores.disposition);
        if (orc != 0 && !out->error[0]) snprintf(out->error, sizeof out->error, "%s", ores.disposition);
        out->work.wall_us = (uint64_t)((now() - T) * 1e6);
        out->exit_code = orc;
        lp_ooda_result_free(&ores);
        return orc;
        #define fw (*fw_ptr)
    }

    double t_s0 = now();
    tier0_open(NULL); table_init(); ctx_open(1);
    double t_s1 = now();
    lp_text *c = lp_text_new(T0);
    if (!c) { snprintf(out->error, sizeof out->error, "cannot open ICU's break iterators\n"); out->exit_code = 1; return 1; }

    InternalFirmware internal;
    int irc=lp_internal_load(c,&internal,out->error,sizeof out->error);
    if (irc) { lp_text_free(c); out->exit_code=irc; return irc; }
    State *st = calloc(1, sizeof(State));
    #undef fw
    st->fw = fw_ptr; st->c = c; st->t_start_s = T; st->trace_out = req->trace_out;
    #define fw (*fw_ptr)
    st->witness_scope = req->witness_scope;
    st->nwitness_scope = req->nwitness_scope;
    st->witness_scoped = req->witness_scoped;
    st->envelope = req->envelope;
    if (fw.lexical[0][0] && !st->lexical.np) lexicalization_of(st->c, &fw, &st->lexical);
    double t_s2 = now();

    Ref pr;
    size_t occurrences = lp_program_decompose(st, CTX[0], req->prompt_text, req->prompt_len, &pr);
    st->prompt = pr.id; st->prompt_tier = pr.tier;
    out->prompt_id = pr.id;
    out->firmware_id = fw.id.image_id;
    if (occurrences > INT_MAX) {
        snprintf(out->error, sizeof out->error, "turn: %zu occurrences exceed the native ordinal type", occurrences);
        state_free(st); lp_text_free(c);
        out->exit_code = 2; return 2;
    }

    if (st->path_error) {
        snprintf(out->error,sizeof out->error,"turn: prompt composition does not cover its UAX segments");
        state_free(st); lp_text_free(c);
        out->exit_code=2; return 2;
    }
    if (st->trace_out) firmware_say(&fw, FW_PULL);

    const char *conninfo = req->conninfo ? req->conninfo : laplace_db();
    int owns_pg = 0;
    PGconn *pg = req->pg;
    if (!pg) { pg = db_read(conninfo); owns_pg = 1; }
    st->pg = pg;
    st->read_counts=db_read_counts(pg);
    if (st->read_counts) st->read_start=*st->read_counts;
    st->rd = reader_new(pg);
    reader_probe_guard(st->rd,allow_reader_probe,st);
    /* The decision and the returned work counter share the same clock. */
    if (fw.nrefuse_witness > 0 && st->pg) lp_program_apply_refuse_witness_scope(st);

    const char *user = (req->user && *req->user) ? req->user : "user";
    const char *session = (req->session && *req->session) ? req->session : "session";
    const char *responder = (req->responder && *req->responder) ? req->responder : "Laplace";
    Ref who, handle = session_handle(user, session, &who);
    st->handle = handle.id;

    int nturn = 0, ordinal = 1;
    if (req->discourse && req->ndiscourse > 0) {
        lp_vec_reserve(&st->disc, req->ndiscourse);
        memcpy(st->disc.v, req->discourse, sizeof(lp_id) * req->ndiscourse);
        st->disc.n = req->ndiscourse;
    }
    if (st->pg && (!req->read_only || (req->session && *req->session && strcmp(req->session, "stateless")))) {
        Claim *tc = session_turns(st->pg, &fw, &handle.id, &nturn, &ordinal);
        st->trips++; st->work.db_probes++;
        /* Framing (including a system prompt) is not supplied dialogue.
         * Append stored roots after the caller's separate discourse keys. */
        if (!req->nprior_messages && nturn > 0) {
            st->stored_start=st->disc.n;
            uint64_t before = reader_trips(st->rd);
            lp_id *turns = lp_alloc((size_t)nturn * sizeof *turns);
            for (int i = 0; i < nturn; i++) turns[i] = tc[i].part[1];
            reader_prefetch_direct(st->rd, turns, (size_t)nturn);
            lp_free(turns);
            uint64_t trips = reader_trips(st->rd) - before;
            st->trips += trips;
            st->work.db_probes += trips;
            for (int i = 0; i < nturn; i++) {
                const lp_id *turn = &tc[i].part[1];
                size_t parts = reader_parts(st->rd, turn, NULL, 0);
                if (parts != 2) {
                    snprintf(out->error, sizeof out->error, "turn: stored turn %d has %zu constituents, expected prompt and response", tc[i].position, parts);
                    free(tc); reader_free(st->rd); if (owns_pg) PQfinish(pg); state_free(st); lp_text_free(c);
                    out->exit_code = 2; return 2;
                }
                lp_vec_reserve(&st->disc, st->disc.n + parts);
                st->disc.n += reader_parts(st->rd, turn, st->disc.v + st->disc.n, parts);
                st->stored_count+=parts;
            }
        }
        free(tc);
    }
    if (nturn==0 && req->nprior_messages>0) {
        size_t turns=0;
        for (size_t i=0;i<req->nprior_messages;i++) turns+=!req->prior_messages[i].assistant;
        if (turns>=INT_MAX) {
            snprintf(out->error,sizeof out->error,"turn: too many prior observations");
            reader_free(st->rd); if (owns_pg) PQfinish(pg); state_free(st); lp_text_free(c);
            out->exit_code=2; return 2;
        }
        nturn=(int)turns; ordinal=nturn+1;
    }
    FrameInput history={0};
    int valid=lp_program_history_input(st,req,&history);
    if (valid<=0) {
        snprintf(out->error,sizeof out->error,"turn: %s",valid<0?"conversation occurrence index overflow":
                 st->stored_count?"stored message failed identity verification":"prior message composition does not cover its UAX segments");
        lp_program_frame_input_free(&history);
        reader_free(st->rd); if (owns_pg) PQfinish(pg); state_free(st); lp_text_free(c);
        out->exit_code=2; return 2;
    }
    lp_id image=pair_id(internal.image,fw.id.image_id);
    lp_id dialogue=lp_program_dialogue_id(st,req,&history);
    st->program_id=compute_program_id(st->c,&pr.id,&image,&dialogue,ordinal);
    out->program_id = st->program_id;
    out->ordinal = ordinal;
    out->turns_before = nturn;
    {
        blake3_hasher h; blake3_hasher_init(&h);
        if (req->seed_value >= 0) { int64_t sv = req->seed_value; blake3_hasher_update(&h, &sv, sizeof sv); }
        else {
            blake3_hasher_update(&h, &pr.id, 16); blake3_hasher_update(&h, fw.id.image_id.b, 16);
            if (fw.seed_session) { blake3_hasher_update(&h, &handle.id, 16); int32_t od = ordinal; blake3_hasher_update(&h, &od, sizeof od); }
        }
        blake3_hasher_finalize(&h, st->seed, 32);
    }

    int want_times = lp_program_cli_times || os_config()->times;
    double t_p0 = now();
    st->prompt_text = req->prompt_text;
    st->prompt_len = req->prompt_len;
    if (resolve_salience(st)) {
        lp_program_frame_input_free(&history);
        snprintf(out->error, sizeof out->error, "turn: invalid or incomplete occurrence salience result");
        reader_free(st->rd);
        if (owns_pg) PQfinish(pg);
        state_free(st); lp_text_free(c);
        out->exit_code = 1;
        return 1;
    }
    double t_sal = now();
    if (want_times && st->trace_out) fprintf(st->trace_out, "[TIME] setup=%.1fms (fw=%.1f t0=%.1f lex=%.1f db=%.1f) salience+mask=%.1fms\n",
        (t_p0 - T) * 1000.0, (t_s0 - T) * 1000.0, (t_s1 - t_s0) * 1000.0, (t_s2 - t_s1) * 1000.0, (t_p0 - t_s2) * 1000.0, (t_sal - t_p0) * 1000.0);
    out->top_salience = st->max_salience;
    for (int i = 0; i < st->nocc; i++) {
        if (st->salience[i] >= st->max_salience && st->max_salience > 0.0) { out->top_salience_id = st->occ[i]; break; }
    }
    resolve_roles(st);
    resolve_polarity(st);
    lp_program_index_occurrences(st);
    lp_vec_reserve(&st->traj, (size_t)st->nocc+1);
    memcpy(st->traj.v, st->occ, sizeof(lp_id) * (size_t)st->nocc);
    st->traj.n = (size_t)st->nocc;
    st->ntraj = st->nocc;

    int nemit = 0;
    char *out_buf = calloc(1, 1); size_t outn = 0;
    const char *disposition = "nothing responds";
    Field fd = { 0 }; Curve *near = NULL; int nnear = 0;

    FrameProjection projection=lp_internal_prepare(&internal,st,req);
    int ungrounded_oov = 0;
    int scan_coverage=INT_MAX;
    JointPlan plan={.first=-1};
    const char *no_joint="abstained: no attested property or relation grounds the prompt's obligations";
    if (projection.active) {
        lp_program_frame_input_free(&history);
        if (!projection.reason)
            projection.proposal.grounds=lp_owed(st,&projection.proposal.by[CH_STRAND],&st->open);
        receipt_resolve(req->receipt_out,&fw.id.image_id,&st->program_id,&pr.id,NULL,user,session,ordinal,nturn,st,NULL);
    } else {
        double tc = now();
        size_t prompt_keys = 2 * (size_t)st->nocc + (size_t)st->nspans + 1;
        if (prompt_keys > (size_t)INT_MAX / 2 || st->disc.n > (size_t)INT_MAX / 2 - prompt_keys) {
            lp_program_frame_input_free(&history);
            snprintf(out->error, sizeof out->error, "turn: discourse exceeds indexed ordinal capacity");
            free(out_buf); reader_free(st->rd); if (owns_pg) PQfinish(pg); state_free(st); lp_text_free(c);
            out->exit_code = 2; return 2;
        }
        lp_idmap *uniq = lp_idmap_new();
        int *bocc = lp_alloc((prompt_keys + st->disc.n) * sizeof *bocc);
        int nb = 0;
        /* Probe exact identities alongside alternatives, including zero
         * frequency positions. Statistics cannot certify a scoped reading
         * or stand in for the holder result in the receipt. */
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i]) continue;
            bool fresh; lp_idmap_put(uniq, &st->occ[i], &fresh);
            if (fresh) bocc[nb++] = i;
            if (st->has_occ_lower[i]) {
                lp_idmap_put(uniq, &st->occ_lower[i], &fresh);
                if (fresh) bocc[nb++] = -(case_slot_base(st) + i);
            }
        }
        for (int i = 0; i < st->nspans; i++) {
            bool fresh; lp_idmap_put(uniq, &st->spans[i].id, &fresh);
            if (fresh) bocc[nb++] = -3 - i;
        }
        {
            bool fresh; lp_idmap_put(uniq, &st->prompt, &fresh);
            if (fresh) bocc[nb++] = -1;
        }
        const int before_discourse = nb;
        for (size_t i = 0; i < st->disc.n; i++) {
            const lp_id *id = st->disc.v + i;
            if (!lp_program_content_id(id)) continue;
            bool fresh; lp_idmap_put(uniq, id, &fresh);
            if (fresh) bocc[nb++] = -2;
        }
        const lp_id *bkeys = lp_idmap_keys(uniq);

        int *hub = lp_zalloc((size_t)(nb ? nb * 2 : 2) * sizeof(int));
        double t_holders=now();
        ForwardHolders initial=forward_holders(st->pg,bkeys,nb,fw.fan,
            st->witness_scope,st->nwitness_scope,st->witness_scoped,hub);
        int nh=initial.n;
        Hold *hh=initial.rows;
        if (lp_program_cli_times && st->trace_out) {
            int claims=0,stood=0,obs_hubs=0,claim_hubs=0;
            for (int r=0;r<nh;r++) if (hh[r].claim) { claims++; stood+=hh[r].stood; }
            for (int k=0;k<nb;k++){ claim_hubs+=hub[2*k]; obs_hubs+=hub[2*k+1]; }
            fprintf(st->trace_out,"[TIME] initial holders=%0.1fms keys=%d rows=%d claims=%d stood=%d observations=%d claim_hubs=%d observation_hubs=%d\n",
                    (now()-t_holders)*1000.0,nb,nh,claims,stood,nh-claims,claim_hubs,obs_hubs);
        }
        if (initial.owner) { st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)PQntuples(initial.owner); }
        if (st->trace_out && st->disc.n) {
            int hits = 0;
            for (int i = 0; i < nh; i++) hits += hh[i].src >= before_discourse;
            fprintf(st->trace_out, "DISCOURSE  %zu occurrences, %d additional keys, %d holder rows\n",
                    st->disc.n, nb - before_discourse, hits);
        }

        /* A packed holder can match more than two neighbouring words.
         * Probe all such new identities together. Preserve both PGresult
         * owners until every consumer of their borrowed paths is done. */
        ForwardHolders phrases={0};
        const int old_base=case_slot_base(st), first_span=st->nspans;
        double t_spans=now();
        int added=lp_program_packed_spans(st,uniq,hh,nh);
        bkeys=lp_idmap_keys(uniq);
        if (added>0) {
            hub=lp_realloc(hub,(size_t)(nb+added)*2*sizeof *hub);
            bocc=lp_realloc(bocc,(size_t)(nb+added)*sizeof *bocc);
            for (int k=0;k<nb;k++) if (bocc[k]<=-old_base) bocc[k]-=added;
            for (int k=0;k<added;k++) bocc[nb+k]=-3-first_span-k;
            phrases=forward_holders(st->pg,bkeys+nb,added,fw.fan,
                st->witness_scope,st->nwitness_scope,st->witness_scoped,hub+2*nb);
            if (phrases.owner) {
                st->trips++; st->work.db_probes++;
                st->work.rows_scanned+=(uint64_t)PQntuples(phrases.owner);
            }
            if (phrases.n<=INT_MAX-nh && phrases.n) {
                initial.rows=hh=lp_realloc(hh,(size_t)(nh+phrases.n)*sizeof *hh);
                for (int r=0;r<phrases.n;r++){
                    hh[nh+r]=phrases.rows[r];
                    hh[nh+r].src+=nb;
                }
                nh+=phrases.n;
            } else if (phrases.n) added=-1;
            if (added>0) nb+=added;
        }
        if (added<0) {
            lp_program_frame_input_free(&history);
            snprintf(out->error,sizeof out->error,"turn: packed span result exceeds indexed ordinal capacity");
            forward_holders_free(&phrases); forward_holders_free(&initial);
            lp_free(hub); lp_free(bocc); lp_idmap_free(uniq);
            free(out_buf); reader_free(st->rd); if (owns_pg) PQfinish(pg);
            state_free(st); lp_text_free(c); out->exit_code=2; return 2;
        }
        if (want_times && st->trace_out)
            fprintf(st->trace_out,"[TIME] packed spans=%.1fms keys=%d rows=%d\n",
                    (now()-t_spans)*1000.0,added,phrases.n);
        if (added && req->receipt_out) {
            fprintf(req->receipt_out,"{\"event\":\"packed_spans\",\"rows\":%d,\"ids\":[",phrases.n);
            for (int i=nb-added;i<nb;i++) {
                char hex[33]; lp_id_hex(&bkeys[i],hex);
                fprintf(req->receipt_out,"%s\"%s\"",i==nb-added?"":",",hex);
            }
            fputs("]}\n",req->receipt_out);
        }
        int *seq_of = lp_alloc(sizeof(int) * (size_t)(nb ? nb : 1));
        for (int i = 0; i < nb; i++) seq_of[i] = i;
        Retrieval retrieval={.history=&history,.keys=uniq,.hub=hub,.sequence=seq_of,
            .positions=bocc,.rows=hh,.nrows=nh,.nkeys=nb,.scan_coverage=INT_MAX};
        lp_internal_retrieve(&internal,st,req,&fd,&retrieval);
        lp_program_frame_input_free(&history);
        projection=retrieval.projection;
        plan=retrieval.plan;
        Bits unreachable=retrieval.unreachable;
        int need_field=retrieval.need_field;
        scan_coverage=retrieval.scan_coverage;
        near=retrieval.near;
        nnear=retrieval.nnear;
        receipt_resolve(req->receipt_out, &fw.id.image_id, &st->program_id, &pr.id, NULL, user, session, ordinal, nturn, st,
                        initial.owner ? &retrieval : NULL);
        if (fw.evidence_layers && !projection.active && !plan.impossible && !envelope_hit(st))
            st->predicate_ends=lp_layer_predicate_ends(st,uniq,hub,hh,nh);
        lp_free(seq_of);
        lp_free(hub); lp_free(bocc); lp_idmap_free(uniq);

        if (req->receipt_out) {
            fprintf(req->receipt_out,"{\"event\":\"coupling_plan\",\"joint\":%s,\"construction\":%s,\"unreachable_by_joint\":[",
                    need_field?"true":"false",projection.active?"true":"false");
            int comma=0;
            for (int i=0;i<st->nocc;i++) if (bit_test(&unreachable,i))
                fprintf(req->receipt_out,"%s%d",comma++?",":"",i);
            fputs("]}\n",req->receipt_out);
        }
        lp_program_receipt_watch(req, st, &fd, "resolve", 0, NULL, 0, NULL, 0);
        if (st->trace_out) {
            double couple_ms = (now() - tc) * 1000.0;
            char idt[33]; lp_id_hex(&pr.id, idt);
            fprintf(st->trace_out, "RESOLVE    prompt %s, tier %d, %d occurrences; session \"%s\" of %s, turn %d (%d before it, %zu discourse entities)\n",
                    idt, pr.tier, st->nocc, session, user, ordinal, nturn, st->disc.n);
            if (!st->prompt_text) {
                lp_id *pref = lp_alloc((size_t)st->nocc * sizeof *pref); size_t npref = 0;
                for (int i = 0; i < st->nocc; i++) if (st->composed[i]) pref[npref++] = st->occ[i];
                if (npref) reader_prefetch(st->rd, pref, npref, 32);
                lp_free(pref);
            }
            fprintf(st->trace_out, "           obligations:");
            for (int i = 0; i < st->nocc; i++) {
                if (st->composed[i]) {
                    if (st->prompt_text && st->occ_len[i] > 0 && st->occ_off[i] + st->occ_len[i] <= st->prompt_len) {
                        fprintf(st->trace_out, " %.*s%s(%.2f)", (int)st->occ_len[i],
                                (const char *)(st->prompt_text + st->occ_off[i]),
                                (bit_word(&st->open, i >> 6) >> (i & 63)) & 1 ? "" : "~", st->role[i]);
                    } else {
                        char *tx = reader_text(st->rd, &st->occ[i], 32);
                        fprintf(st->trace_out, " %s%s(%.2f)", tx, (bit_word(&st->open, i >> 6) >> (i & 63)) & 1 ? "" : "~", st->role[i]);
                        free(tx);
                    }
                }
            }
            fprintf(st->trace_out, "\n");
            int routes[R_KINDS] = { 0 };
            for (int z = 0; z < fd.n; z++) for (int k = 0; k < R_KINDS; k++) routes[k] += fd.c[z].routes[k];
            fprintf(st->trace_out, "COUPLE     %d entities respond:", fd.n);
            for (int k = 0; k < R_KINDS; k++) if (routes[k]) fprintf(st->trace_out, " %d by %s", routes[k], RK[k]);
            fprintf(st->trace_out, "   (%.1f ms)\n", couple_ms);
        }
        if (projection.active && !projection.reason)
            projection.proposal.grounds=lp_owed(st,&projection.proposal.by[CH_STRAND],&st->open);
        Bits unknown=lp_open_unknowns(st);
        /* A scoped construction can identify a participant supplied by
         * the conversation itself. Otherwise subtract actual support from
         * all open unknowns in one pass, preserving the unresolved positions. */
        for (int z=0;!projection.active && z<fd.n && bit_any(&unknown);z++){
            const Cell *x=fd.c+z;
            if (x->evidence_conf>0.0) {
                Bits proof=x->evidence_support;
                bit_intersect(st->pool,&proof,&x->direct_support);
                bit_clear(st->pool,&unknown,&proof);
            }
        }
        if (!projection.active && !bit_any(&unreachable))
            lp_joint_unknown_suffix(st,&plan,&unknown);
        ungrounded_oov=!projection.active && bit_any(&unknown);
        if (req->receipt_out && ungrounded_oov){
            fputs("{\"event\":\"unresolved_occurrences\",\"indices\":[",req->receipt_out);
            int comma=0;
            for (int i=0;i<st->nocc;i++) if (bit_test(&unknown,i))
                fprintf(req->receipt_out,"%s%d",comma++?",":"",i);
            fputs("]}\n",req->receipt_out);
        }
        if (req->receipt_out && plan.required && plan.first>=0 && !envelope_hit(st))
            fprintf(req->receipt_out,"{\"event\":\"joint_plan\",\"evidence_bound\":%d,\"required\":%d,\"suffix_first\":%d,\"successors\":%d,\"impossible\":%s}\n",
                    plan.bound,plan.required,plan.first,plan.count,plan.impossible?"true":"false");
        lp_internal_expand(&internal,st,req,&fd,!projection.active && !ungrounded_oov && !plan.impossible,want_times);
        if (st->predicate_ends) { lp_idmap_free(st->predicate_ends); st->predicate_ends=NULL; }
        lp_vec_free(&st->predicate_hits);
        forward_holders_free(&phrases); forward_holders_free(&initial);
    }

    double t_fol0 = now();
    Bind *bind = calloc((size_t)st->nocc + 1, sizeof(Bind));
    Readings R = { 0 };
    /* Resolving the field is local. A denied DB probe must never change
     * binding order or turn it into an all-pairs comparison. */
    if (projection.active || envelope_hit(st)) {
        for (int i = 0; i < st->nocc; i++) bind[i].choice = -1;
    } else {
        lp_program_readings_build(st, &fd, bind, &R);
    }
    lp_idmap *skipped = lp_idmap_new();

    double mean_role = lp_mean_composed_role(st);
    /* Form can rank an independently grounded proposal. Containment in a
     * similar curve cannot discharge an outstanding prompt obligation. */
    lp_idmap *distances = lp_idmap_sized(sizeof(double));
    for (int i = 0; i < nnear; i++) {
        bool fresh;
        double *d = lp_idmap_get(distances, &near[i].id, &fresh);
        if (fresh || near[i].d < *d) *d = near[i].d;
        free(near[i].v);
    }
    free(near);

    int nambig = 0, nbound = projection.active ? 0 : lp_program_orient(st, &fd, bind, &R, &nambig), ncentre = 0, capped = 0;
    lp_id *centre = lp_alloc((size_t)st->nocc * sizeof *centre);
    for (int i = 0; i < st->nocc; i++) {
        capped |= bind[i].capped;
        if (bind[i].choice >= 0 && bit_test(&st->open, i)) {
            const Cell *reading=fd.c+bind[i].choice;
            /* An assigned value can answer the occurrence. Start a further
             * search from its actual origin unless it has a route of its own. */
            centre[ncentre++] = reading->onward==ROUTE_PROPERTY ? st->occ[i] : reading->id;
        }
    }
    free(R.cand); free(R.first);

    /* A structural posting overflow says nothing about the claim
     * adjacency. Only an unresolved identity lacks a search origin. */
    if (!ncentre) {
        for (int i = 0; i < st->nocc; i++) {
            if (bit_test(&st->open, i) && !st->oov_occ[i] && lp_is_anchor_occ(st, i, mean_role)) centre[ncentre++] = st->occ[i];
        }
        if (!ncentre) {
            for (int i = 0; i < st->nocc; i++) {
                if (bit_test(&st->open, i) && !st->oov_occ[i] && st->role[i] > 0.0) centre[ncentre++] = st->occ[i];
            }
        }
    }
    if (st->trace_out) fprintf(st->trace_out, "ROUTE      hops %d, fan %d, k %g, lambda %g, emit at most %d, from %d centre%s\n", fw.hops, fw.fan, fw.k, fw.lambda, max_emit_eff, ncentre, ncentre == 1 ? "" : "s");

    const lp_highway *hw = lp_highway_map(NULL);
    Bits init_operand_mask = { 0 };
    int init_fa = -1, init_la = -1;
    int n_init_operands = build_operand_anchor_mask(st, hw, &st->open, mean_role, &init_operand_mask, &init_fa, &init_la);
    int prompt_was_coordinated = (n_init_operands >= 2) ? lp_program_prompt_anchors_coordinated(st, hw, init_fa, init_la) : 0;
    Bits shared = {0};
    if (prompt_was_coordinated && fw.combine_clauses && n_init_operands > 2) {
        shared = shared_trajectory_anchors(st, &fd, hw, init_operand_mask);
        if (bit_count_and(&shared, &shared) != 1) shared = (Bits){0};
        bit_clear(st->pool, &init_operand_mask, &shared);
    }

    double t_sc0 = now();
    int fd_before_scan = fd.n;
    Next *early_next=plan.next;
    int early_first=plan.first, early_count=plan.count;
    int need_scan = !plan.impossible;
    /* The resource contract controls whether work can be performed.
     * Determine the outstanding obligations the same way for every caller. */
    if (!plan.impossible && !ungrounded_oov && n_init_operands > 0) {
        int coord_sc = (n_init_operands >= 2) ? prompt_was_coordinated : 1;
        if (!coord_sc) {
            int has_joint = 0, existing_evidence = 0;
            for (int z = 0; z < fd.n && !has_joint; z++) {
                const Cell *cx = &fd.c[z];
                /* Navigation may add direct support to existing evidence.
                 * Do not prune even if this cell is not yet realizable. */
                if (cx->evidence_conf>0.0 && bit_count_and(&cx->evidence_support,&init_operand_mask)==n_init_operands)
                    existing_evidence=1;
                if (!cx->has_r || cx->lateral_hop || !lp_program_is_realizable_answer_cell(st, hw, cx)) continue;
                if (!(cx->evidence_conf > 0.0)) continue;
                Bits jsup = cx->direct_support;
                bit_intersect(st->pool, &jsup, &cx->evidence_support);
                if (bit_count_and(&jsup, &init_operand_mask) == n_init_operands) has_joint = 1;
            }
            if (has_joint) need_scan = 0;
            else if (!projection.active && !existing_evidence && ncentre>0 &&
                     scan_coverage<n_init_operands && !envelope_hit(st)) {
                /* No single incident claim can cover the positive operands.
                 * An ordered continuation is independently eligible. Read
                 * it once, in scope, and keep SCAN for its ranking if found. */
                if (early_first<0) early_first=lp_program_joint_first(st,init_operand_mask,NULL,NULL,NULL);
                if (early_first>=0 && early_first<st->ntraj-1 && st->ntraj==st->nocc) {
                    if (plan.first<0) early_count=follows(st,&early_next,early_first);
                    if (!early_count && !envelope_hit(st)) need_scan=0;
                    if (req->receipt_out && !envelope_hit(st))
                        fprintf(req->receipt_out,"{\"event\":\"scan_plan\",\"claim_coverage_bound\":%d,\"required\":%d,\"successors\":%d,\"scan\":%s}\n",
                                scan_coverage,n_init_operands,early_count,need_scan?"true":"false");
                } else early_first=-1;
            }
        } else {
            if (open_anchors_covered_in_field(st, &fd, hw, &init_operand_mask, NULL, 0, skipped))
                need_scan = 0;
        }
    }
    if (!projection.active && !ungrounded_oov && need_scan && !envelope_hit(st) && ncentre > 0) {
        lp_program_scan(st, &fd, centre, ncentre);
        if (fd.n > fd_before_scan) lp_spectral_field_build(st, &fd);
    }
    lp_free(centre);
    double t_sc1 = now();
    lp_program_receipt_frontier(req->receipt_out, st, &fd, hw, bind);
    if (want_times && st->trace_out)
        fprintf(st->trace_out, "[TIME] follows+orient=%.1fms scan=%.1fms\n",
                (t_sc0 - t_fol0) * 1000.0, (t_sc1 - t_sc0) * 1000.0);
    if (st->trace_out) fprintf(st->trace_out, "COMPOSE    a frontier of %d\n", fd.n);

    disposition = ungrounded_oov ? "abstained: unknown entity in prompt has no grounding in substrate" : (nbound || fd.n) ? "unresolved" : (st->refused && !fd.n) ? "refused: blocked by active firmware policy" : capped ? "resource-bounded: no joint binding among the candidates weighed" : "unresolved: nothing responds in scope";
    int budget = ungrounded_oov ? 0 : max_emit_eff;
    if (plan.impossible) { disposition=no_joint; budget=0; }
    if (projection.active) {
        if (projection.reason) { budget = 0; disposition = projection.reason; }
        else budget = max_emit_eff;
    }
    double owed0 = lp_obligation_mass(st, &st->open, &st->open);
    double conf_sum = 0.0;
    double *basis_raw = calloc(LP_NOVELTY_DIM * LP_NOVELTY_DIM, sizeof(double));
    double *basis_Q = calloc(LP_NOVELTY_DIM * LP_NOVELTY_DIM, sizeof(double));
    int n_basis = 0;
    int step_in_memory_frontier = 0;
    int ordered_first=-1;
    int answer_ready = 0;
    lp_vec(PendingStep) pending = {0};

    for (int step = 0; step < budget; step++) {
        /* A database probe can consume the entire budget before step zero. */
        if (envelope_hit(st)) break;
        double step_mean_r = lp_mean_composed_role(st);
        Bits anchor_mask = { 0 };
        Bits content_mask = { 0 };
        int coord_single_clause = 0;
        if (prompt_was_coordinated && bit_count_and(&st->open, &init_operand_mask) > 0) {
            anchor_mask = st->open;
            bit_intersect(st->pool, &anchor_mask, &init_operand_mask);
            if (fw.combine_clauses && bit_count_and(&anchor_mask, &anchor_mask) >= 2) {
                for (int i = 0; i < st->nocc; i++) {
                    if (bit_test(&anchor_mask, i)) {
                        bit_set(st->pool, &content_mask, i);
                        coord_single_clause = 1;
                        break;
                    }
                }
            } else {
                content_mask = anchor_mask;
            }
        } else {
            for (int i = 0; i < st->nocc; i++) {
                if (!st->composed[i] || !bit_test(&st->open, i)) continue;
                if (lp_is_anchor_occ(st, i, step_mean_r)) {
                    bit_set(st->pool, &anchor_mask, i);
                    bit_set(st->pool, &content_mask, i);
                }
            }
        }
        if (!bit_count_and(&anchor_mask, &anchor_mask)) {
            for (int i = 0; i < st->nocc; i++) {
                if (st->composed[i] && bit_test(&st->open, i)) {
                    bit_set(st->pool, &anchor_mask, i);
                    bit_set(st->pool, &content_mask, i);
                }
            }
        }
        if (!bit_count_and(&content_mask, &content_mask)) content_mask = anchor_mask;
        Bits clause_operands = content_mask;
        int shared_clause = bit_count_and(&shared, &st->open) > 0 &&
                            bit_count_and(&content_mask, &init_operand_mask) > 0;
        if (shared_clause) {
            bit_union(st->pool, &content_mask, &shared);
            anchor_mask = content_mask;
        }
        int multi_anc_prompt = bit_count_and(&content_mask, &content_mask) >= 2;

        Next *nx = NULL;
        int nn = 0;
        const int joint = shared_clause || !nemit;
        if (!projection.active && !step_in_memory_frontier && !envelope_hit(st)) {
            int first = joint ? lp_program_suffix_first(st,content_mask) : ordered_first;
            if (step==0 && early_first>=0 && first==early_first) {
                nn=early_count; nx=early_next; early_next=NULL;
            } else nn = follows(st,&nx,first);
        }
        /* One slot per successor, field cell and possible prompt chain.
         * Additional form nominations are reserved once their count is known. */
        size_t pcap = projection.active ? 1 : (size_t)fd.n + (size_t)nn + (size_t)st->nocc + 1;
        Prop *pp = NULL;
        size_t allocated = 0;
        lp_reserve((void **)&pp, &allocated, pcap, sizeof *pp);
        int np = 0;
        if (projection.active) {
            pp[np++] = projection.proposal;
        } else {
        lp_idmap *proposed_ids = lp_idmap_new();
        for (int i = 0; i < nn; i++) {
            if (!lp_program_is_realizable_id(st, hw, &nx[i].id)) continue;
            if (lp_idmap_find(skipped,&nx[i].id)>=0) continue;
            lp_idmap_put(proposed_ids,&nx[i].id,NULL);
            Prop p; memset(&p, 0, sizeof p);
            p.id = nx[i].id; p.kind = P_FOLLOW; p.cont = nx[i].len; p.times = nx[i].times; p.occ = -1; p.shape = INFINITY;
            p.ordered_path=nx[i].path;
            const Cell *x = cell_find(&fd, &nx[i].id);
            if (x) { p.conf = x->has_r ? lp_confidence(&x->r, fw.k) : 0.0; }
            lp_program_weigh_prop(st, &fd, hw, &content_mask, multi_anc_prompt, &p); pp[np++] = p;
        }
        lp_free(nx);
        int have_attested_claim = 0;
        for (int z = 0; z < fd.n && !have_attested_claim; z++) {
            const Cell *x = &fd.c[z];
            if (!x->hub && bit_count_and(&x->support, &st->open) &&
                (x->has_r || x->routes[R_CLAIM] > 0 || x->routes[R_SCAN] > 0 || x->routes[R_LAYER] > 0 || x->routes[R_DISCOURSE] > 0))
                have_attested_claim = 1;
        }
        for (int z = 0; z < fd.n; z++) {
            const Cell *x = &fd.c[z];
            if (!bit_count_and(&x->support, &st->open)) continue;
            int joint_obs = (x->segment || x->traj_votes >= 2) && bit_count_and(&x->support, &content_mask) >= 2;
            if (have_attested_claim && !joint_obs && !x->has_r && !x->routes[R_CLAIM] && !x->routes[R_SCAN] && !x->routes[R_LAYER] && !x->routes[R_DISCOURSE])
                continue;
            if (!lp_program_is_realizable_answer_cell(st, hw, x)) continue;
            int already = 0;
            for (int k = 0; k < nemit && !already; k++) already = lp_id_eq(&st->emitted.v[k], &x->id);
            if (already || lp_idmap_find(skipped,&x->id)>=0 || lp_idmap_find(proposed_ids,&x->id)>=0) continue;
            Prop fp; memset(&fp, 0, sizeof fp); fp.id = x->id; fp.kind = P_CHAIN; fp.occ = -1; fp.shape = INFINITY;
            double raw_xc = x->has_r ? lp_confidence(&x->r, fw.k) : 0.0;
            fp.conf = (x->chain_conf > 0.0) ? lp_cond_parallel(raw_xc, x->chain_conf) : raw_xc;
            lp_program_weigh_prop(st, &fd, hw, &content_mask, multi_anc_prompt, &fp);
            if (fp.grounds > 0) { lp_idmap_put(proposed_ids,&fp.id,NULL); pp[np++] = fp; }
        }
        lp_idmap_free(proposed_ids);
        int need_chain = (np == 0);
        if (step == 0 && need_chain && fw.nalt > 0 && st->nocc > 0 && !envelope_hit(st)) {
            int *cand_occ = lp_alloc((size_t)st->nocc * sizeof *cand_occ);
            double *cand_sc = lp_alloc((size_t)st->nocc * sizeof *cand_sc);
            int ncand_occ = 0;
            for (int i = 0; i < st->nocc; i++) {
                if (!st->composed[i] || !bit_test(&st->open, i)) continue;
                /* Each distinct open operand can ground a chain. Search in
                 * role/salience order without a posting-count veto. */
                int dup = 0;
                for (int k = 0; k < ncand_occ && !dup; k++) dup = lp_id_eq(&st->occ[cand_occ[k]], &st->occ[i]);
                if (!dup) {
                    cand_occ[ncand_occ] = i;
                    cand_sc[ncand_occ] = lp_cond_series(st->role[i] > 0.0 ? st->role[i] : fw.lambda,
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
                const lp_id *rd_id = (bind[idx].choice >= 0) ? &fd.c[bind[idx].choice].id : NULL;
                if (chain_from(st, &st->occ[idx], rd_id, &ans, &last)) {
                    if (!lp_program_is_realizable_id(st, hw, &ans)) continue;
                    int already = 0;
                    for (int k = 0; k < nemit && !already; k++) already = lp_id_eq(&st->emitted.v[k], &ans);
                    already |= lp_idmap_find(skipped,&ans)>=0;
                    already |= lp_prompt_first(st,&ans)>=0;
                    for (int k = 0; k < np && !already; k++) already = lp_id_eq(&pp[k].id, &ans);
                    if (already) continue;
                    Prop cp; memset(&cp, 0, sizeof cp); cp.id = ans; cp.kind = P_CHAIN; cp.occ = idx; cp.shape = INFINITY;
                    cp.chain_claim = last.claim;
                    cp.conf = lp_confidence(&last.r, fw.k); bit_set(st->pool, &cp.by[CH_STRAND], idx); cp.agree = 1;
                    cp.cont = 0;
                    cp.grounds = lp_owed(st, &cp.by[CH_STRAND], &st->open);
                    if (cp.grounds == 0) cp.grounds = (int)(st->role[idx] * 1000.0 + 0.5);
                    pp[np++] = cp;
                }
            }
            lp_free(cand_occ); lp_free(cand_sc);
        }
        if (step == 0) {
            for (int z = 0; z < np; z++) {
                const double *d = lp_idmap_lookup(distances,&pp[z].id);
                if (d) pp[z].shape = *d;
            }
        }
        if (step > 0 && !step_in_memory_frontier && st->pass.n >= 2 && !envelope_hit(st)) {
            if (st->pass.n > INT_MAX) {
                lp_free(pp); st->work.truncated=1;
                disposition="truncated: shape input exceeds indexed ordinal capacity"; break;
            }
            int wn = (int)st->pass.n;
            const lp_id *win = st->pass.v;
            Curve *an = NULL;
            int na = shape_near(st, win, wn, NULL, NULL, 0, &an);
            lp_reserve((void **)&pp, &allocated, (size_t)np+(size_t)na, sizeof *pp);
            lp_idmap *indices=lp_idmap_new();
            for (int z=0;z<np;z++) *lp_idmap_value(indices,lp_idmap_put(indices,&pp[z].id,NULL))=(uint32_t)z;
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
                if (lp_idmap_find(skipped,id)>=0) continue;
                bool fresh;
                uint32_t *have = lp_idmap_get(indices,id,&fresh);
                if (!fresh) { if (an[c_].d < pp[*have].shape) pp[*have].shape = an[c_].d; continue; }
                *have=(uint32_t)np;
                Prop sp; memset(&sp, 0, sizeof sp); sp.id = *id; sp.kind = P_SHAPE; sp.occ = -1; sp.shape = an[c_].d;
                const Cell *x = cell_find(&fd, id); if (x) { sp.conf = x->has_r ? lp_confidence(&x->r, fw.k) : 0.0; }
                lp_program_weigh_prop(st, &fd, hw, &content_mask, multi_anc_prompt, &sp); pp[np++] = sp;
            }
            for (int c_ = 0; c_ < na; c_++) free(an[c_].v);
            free(an); lp_idmap_free(indices);
        }

        {
            int has_attested_valid = 0;
            int has_anchor_attested_valid = 0;
            for (int z = 0; z < np; z++) {
                if (lp_verified_follow(&pp[z])) continue;
                const Cell *cx = cell_find(&fd, &pp[z].id);
                Bits strand_sup = pp[z].by[CH_STRAND];
                if (cx && (cx->has_r || cx->routes[R_CLAIM] > 0 || cx->routes[R_LAYER] > 0 || cx->routes[R_SCAN] > 0 || cx->routes[R_DISCOURSE] > 0)) {
                    bit_union(st->pool, &strand_sup, &cx->support);
                }
                if (pp[z].conf <= 0.0) {
                    Bits sup_all = strand_sup;
                    for (int c_ = 0; c_ < 3; c_++)
                        bit_union(st->pool, &sup_all, &pp[z].by[c_]);
                    if (!bit_count_and(&sup_all, &anchor_mask)) pp[z].grounds = 0;
                }
                if (pp[z].conf > 0.0 && pp[z].grounds > 0) {
                    has_attested_valid = 1;
                    if (bit_count_and(&strand_sup, &anchor_mask) > 0)
                        has_anchor_attested_valid = 1;
                }
            }
            if (has_attested_valid) {
                int keep_n = 0;
                for (int z = 0; z < np; z++) {
                    if (lp_verified_follow(&pp[z])) { pp[keep_n++]=pp[z]; continue; }
                    const Cell *cx = cell_find(&fd, &pp[z].id);
                    int joint_traj = cx && cx->traj_votes >= 2 && bit_count_and(&cx->direct_support, &anchor_mask) >= 2;
                    if (pp[z].conf <= 0.0 && !joint_traj) continue;
                    if (has_anchor_attested_valid && !joint_traj) {
                        Bits strand_sup = pp[z].by[CH_STRAND];
                        if (cx && (cx->has_r || cx->routes[R_CLAIM] > 0 || cx->routes[R_LAYER] > 0 || cx->routes[R_SCAN] > 0 || cx->routes[R_DISCOURSE] > 0)) {
                            bit_union(st->pool, &strand_sup, &cx->support);
                        }
                        if (!bit_count_and(&strand_sup, &anchor_mask)) continue;
                    }
                    pp[keep_n++] = pp[z];
                }
                np = keep_n;
            }
        }

        if (np) {
            int proposed = np;
            lp_program_receipt_watch(req, st, &fd, "propose", step+1, NULL, 0, pp, np);
            if (joint) np = lp_program_joint_proposals(st, &fd, pp, np, content_mask);
            if (nemit) np = lp_program_continue_proposals(st, &fd, pp, np, content_mask);
            lp_program_receipt_watch(req, st, &fd, "ground", step+1, NULL, 0, pp, np);
            if (req->receipt_out)
                fprintf(req->receipt_out, "{\"event\":\"grounding\",\"step\":%d,\"proposed\":%d,\"eligible\":%d}\n",
                        step + 1, proposed, np);
            if (!np && !nemit && !envelope_hit(st))
                disposition = no_joint;
        }
        }
        if (!np) {
            lp_free(pp);
            if (!nemit && nambig > 0 && fw.tie == FW_TIE_ASK && strncmp(disposition, "abstained:", 10) != 0) {
                if (envelope_hit(st)) break;
                char *clarify = strdup("Multiple interpretations match the prompt; please specify the intended sense.");
                lp_program_append_out(&out_buf, &outn, clarify, 0, fw.combine_clauses);
                free(clarify);
                disposition = "ambiguous: clarified with prompt";
            } else if (!nemit && strncmp(disposition, "abstained:", 10) != 0) {
                if (ncentre || !strncmp(disposition,"unresolved",10))
                    disposition = "abstained: nothing follows and nothing grounds what is open";
            }
            break;
        }
        if (!step && !projection.active && fw.nearest<0)
            lp_program_shape_proposals(st,pp,np);
        /* Use only the attested source sense of the elected proof. Sharing a
         * concept with a more common reading cannot lend it that usage. */
        for (int z=0;z<np;z++) {
            pp[z].source_uses=0;
            if (!st->lexical.has_usage || pp[z].kind!=P_CHAIN || !fd.m) continue;
            const Cell *x=cell_find(&fd,&pp[z].id);
            if (!x || x->activity_evidence || lp_id_eq(&x->lexical_source,&(lp_id){{0}})) continue;
            const Cell *sense=cell_find(&fd,&x->lexical_from);
            if (sense) pp[z].source_uses=sense->best_uses;
        }
        if (projection.active || !st->rd) lp_sort(pp, (size_t)np, sizeof(Prop), lp_program_elect);
        if (np > 0 && !projection.active && st->rd) {
            size_t npre = (size_t)np;
            lp_id *top_ids = lp_alloc(npre * sizeof *top_ids);
            uint64_t reader_before = reader_trips(st->rd);
            lp_program_prefetch_proposals(st,&fd,pp,npre,top_ids);
            lp_sort(pp,npre,sizeof *pp,lp_program_elect);
            for (size_t z = 0; z < npre; z++) top_ids[z] = pp[z].id;

            const lp_list *lang_list = hw ? lp_highway_list(hw, "language") : NULL;
            if (lang_list) {
                for (size_t z = 0; z < npre; z++) {
                    if (pp[z].grounds <= 0 || lp_verified_follow(&pp[z])) continue;
                    if (lp_highway_slot(hw, lang_list, &pp[z].id) >= 0) { pp[z].grounds = 0; continue; }
                    /* A language pair has exactly two parts. Parentheses and
                     * rendered length say nothing about attestation. */
                    lp_id lparts[2];
                    if (reader_field(st->rd,&pp[z].id,2,1,&lparts[1]) &&
                        lp_highway_slot(hw,lang_list,&lparts[1])>=0 &&
                        reader_field(st->rd,&pp[z].id,2,0,&lparts[0])) {
                        int matched_l = (st->nlang == 0);
                        for (int y = 0; y < st->nlang && !matched_l; y++)
                            matched_l = lp_id_eq(&lparts[1], &st->lang[y]);
                        if (!matched_l) { pp[z].grounds = 0; continue; }
                        pp[z].id = lparts[0];
                        top_ids[z] = lparts[0];
                        pp[z].inlang = 1;
                    }
                }
                if (st->nlang > 0 && st->pg && npre > 0 && fw.language[0][0]) {
                    const lp_id lp_lang_rel = fw.id.language[0];
                    Ids lq_ids = {0};
                    lp_vec(size_t) candidate = {0};
                    for (size_t z = 0; z < npre; z++) {
                        if (pp[z].grounds <= 0 || pp[z].inlang) continue;
                        for (int y = 0; y < st->nlang; y++) {
                            lp_id t1[3] = { lp_lang_rel, st->lang[y], top_ids[z] };
                            lp_id t2[3] = { top_ids[z], lp_lang_rel, st->lang[y] };
                            lp_id_compose(t1, 3, lp_vec_add(&lq_ids));
                            lp_id_compose(t2, 3, lp_vec_add(&lq_ids));
                            lp_push(&candidate,z); lp_push(&candidate,z);
                        }
                    }
                    for (size_t at=0;at<lq_ids.n;) {
                        size_t len=lq_ids.n-at;
                        if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
                        if (!require_probes(st,1)) break;
                        uint8_t *present=lp_alloc(len);
                        lp_rating *rs=lp_alloc(len*sizeof *rs);
                        standings_of_ids(st->pg,lq_ids.v+at,(int)len,st->witness_scope,st->nwitness_scope,
                                         st->witness_scoped,rs,NULL,present);
                        st->trips++; st->work.db_probes++;
                        for (size_t k=0;k<len;k++) if (present[k]) {
                            st->work.rows_scanned++;
                            if (rs[k].rating>LP_GLICKO_RATING) pp[candidate.v[at+k]].inlang=1;
                        }
                        lp_free(rs); lp_free(present);
                        at+=len;
                    }
                    lp_vec_free(&lq_ids); lp_vec_free(&candidate);
                }
            }
            uint64_t reads=reader_trips(st->rd)-reader_before;
            st->trips+=reads;
            st->work.db_probes+=reads;

            int compare_shared = 0;
            for (int k=0;k<fw.nelect;k++) compare_shared |= fw.elect[k] == FW_E_SHARED;
            if (compare_shared && st->pg && npre > 1) {
                if (!require_probes(st, 1)) {
                    lp_free(top_ids); lp_free(pp);
                    disposition = "truncated: candidate salience budget exhausted";
                    break;
                }
                double t_cs0 = now();
                int ncsal = 0;
                /* A definition and a name reached via the same attested
                 * sense meet at the same concept. lexical_to is deliberately
                 * empty for definitions. lexical_source identifies a valid
                 * projection and is cleared when another proof replaces it. */
                for (size_t z = 0; z < npre; z++) {
                    const Cell *x = cell_find(&fd, &pp[z].id);
                    if (x && !lp_id_eq(&x->lexical_source, &(lp_id){{0}}))
                        top_ids[z] = x->lexical_concept;
                }
                lp_idmap *concepts=lp_idmap_new();
                for (size_t z=0;z<npre;z++) lp_idmap_put(concepts,&top_ids[z],NULL);
                st->work.db_probes++;
                ncsal=(int)lp_idmap_count(concepts);
                LpPostingStats *csal=lp_alloc((size_t)ncsal*sizeof *csal);
                posting_stats_of(st->pg,lp_idmap_keys(concepts),ncsal,NULL,NULL,csal);
                st->trips++;
                st->work.rows_scanned += (uint64_t)ncsal;
                if (want_times && st->trace_out && step == 0)
                    fprintf(st->trace_out, "[TIME] cand_salience(%zu)=%.1fms\n", npre, (now() - t_cs0) * 1000.0);
                /* Posting counts order the shared key only. They cannot
                 * erase coverage, rescale confidence or veto a candidate. */
                for (size_t z=0;z<npre;z++) {
                    size_t row=(size_t)lp_idmap_find(concepts,top_ids+z);
                    pp[z].meeting_df=csal[row].df;
                }
                lp_idmap_free(concepts);
                lp_free(csal);
            }

            lp_free(top_ids);
            if (step > 0 && n_basis > 0) {
                for (size_t z = 0; z < npre; z++) {
                    if (pp[z].grounds <= 0) continue;
                    double vz[LP_NOVELTY_DIM];
                    if (lp_program_build_prop_novelty_vec(st, &fd, &pp[z], vz)) {
                        double nov = lp_program_novelty_qr_residual(basis_Q, n_basis, vz);
                        const Cell *cxn = cell_find(&fd, &pp[z].id);
                        int fresh_open_anc = cxn && !cxn->lateral_hop && bit_count_and(&cxn->direct_support, &anchor_mask) > 0;
                        if (nov <= (fresh_open_anc ? 0.25 : 1e-4)) pp[z].grounds = 0;
                        else if (!fresh_open_anc) pp[z].grounds = (int)((double)pp[z].grounds * (nov * nov) + 0.5);
                    }
                }
            }

            int keep_n = 0;
            for (int z = 0; z < np; z++) {
                if (lp_program_is_lexical_tuple_id(st, hw, &pp[z].id)) {
                    lp_idmap_put(skipped,&pp[z].id,NULL);
                    continue;
                }
                pp[keep_n++] = pp[z];
            }
            np = keep_n;
            if (!np) {
                lp_free(pp);
                if (!nemit && strncmp(disposition, "abstained:", 10) != 0)
                    disposition = !envelope_hit(st) ? "abstained: no grounded answer in substrate" : disposition;
                break;
            }
            lp_sort(pp, (size_t)np, sizeof(Prop), lp_program_elect);
            if (st->trace_out && step == 0) {
                /* A preview for the human trace only. Election above sees every
                 * candidate. Report its full cardinality and use handles so
                 * tracing cannot trigger realization probes before selection. */
                int preview=np<5 ? np : 5;
                fprintf(st->trace_out,"           candidates=%d showing=%d\n",np,preview);
                for (int dz = 0; dz < preview; dz++) {
                    char id[33]; id_text(&pp[dz].id,id);
                    fprintf(st->trace_out, "           cand %d: %s g=%d cont=%d agr=%d hds=%zu cooc=%ld wk=%ld conf=%.3f meeting_df=%lld f=%.5f inl=%d\n",
                            dz + 1, id, pp[dz].grounds, pp[dz].cont, pp[dz].agree, pp[dz].heads,
                            pp[dz].cooc, pp[dz].walk, pp[dz].conf, (long long)pp[dz].meeting_df, pp[dz].force, pp[dz].inlang);
                }
            }
        }
        if (!pp[0].grounds && (nemit == 0 || bit_count_and(&st->open, &st->open))) {
            lp_free(pp); if (!nemit) disposition = "abstained: what follows grounds nothing that is owed"; break;
        }

        int *tied = lp_alloc((size_t)np * sizeof *tied);
        int nt = 0;
        for (int z = 0; z < np; z++) if (!z || lp_program_cannot_tell(&pp[0], &pp[z], &fw)) tied[nt++] = z;
        int pick = 0;
        if (nt > 1) {
            if (fw.tie == FW_TIE_DRAW) pick = tied[(int)(draw(st, 0x5e1ec7u, (uint32_t)step, 0) * nt)];
            else if (fw.tie == FW_TIE_ASK && !nemit) {
                reader_want(st->rd, &pp[tied[0]].id);
                reader_want(st->rd, &pp[tied[1]].id);
                char *t0 = reader_text(st->rd, &pp[tied[0]].id, 0);
                char *t1 = reader_text(st->rd, &pp[tied[1]].id, 0);
                const char ask[]="Multiple equally supported readings found (%s vs %s); which did you intend?";
                size_t capacity=sizeof ask+strlen(t0)+strlen(t1);
                char *askbuf=xrealloc(NULL,capacity);
                snprintf(askbuf,capacity,ask,t0,t1);
                free(t0); free(t1); lp_free(tied); lp_free(pp);
                if (envelope_hit(st)) { free(askbuf); break; }
                lp_program_append_out(&out_buf, &outn, askbuf, 0, fw.combine_clauses);
                free(askbuf);
                disposition = "ambiguous: proposals the evidence cannot tell apart, and the firmware asks";
                break;
            }
        }
        Prop sel = pp[pick]; lp_free(tied); lp_free(pp);

        lp_id realize_id = sel.id;
        int local_value=sel.kind==P_BOUND || sel.kind==P_COMPUTED;
        if (!local_value) {
            lp_id rparts[2];
            size_t rnp=reader_parts(st->rd,&sel.id,NULL,0);
            if (rnp==2) reader_parts(st->rd,&sel.id,rparts,2);
            int rl0 = 0, rl1 = 0; uint32_t rs0 = 0, rs1 = 0;
            int tail_is_tag = hw && rnp == 2 && (lp_highway_bank_of(hw, &rparts[1], NULL) || lp_reading_of(hw, &rparts[1], &rl1, &rs1));
            int head_is_tag = hw && rnp == 2 && (lp_highway_bank_of(hw, &rparts[0], NULL) || lp_reading_of(hw, &rparts[0], &rl0, &rs0));
            if (rnp == 2 && tail_is_tag && !head_is_tag) realize_id = rparts[0];
        }
        char *tx = NULL;
        size_t tl = 0;
        if (local_value) {
            /* Only the UAX occurrence that supplied the answer may echo. This
             * works for a novel name without asking the DB to render an OOV ID. */
            int i = sel.occ;
            if (projection.prior_stored) {
                lp_id checked;
                tx=reader_full_text(st->rd,&realize_id,&tl);
                if (tx && (!lp_text_id(st->c,tx,tl,&checked) || !lp_id_eq(&realize_id,&checked))) {
                    free(tx); tx=NULL;
                }
            } else if (projection.prior_answer) {
                lp_id checked;
                tl=projection.prior_length;
                if (lp_text_id(st->c,projection.prior_answer,tl,&checked) && lp_id_eq(&realize_id,&checked)) {
                    tx=projection.prior_answer;
                    projection.prior_answer=NULL;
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
                disposition = "abstained: bound occurrence failed identity verification";
                break;
            }
        } else {
            reader_want(st->rd, &realize_id);
            /* REALIZE needs the whole value. A display prefix changes both the
             * echo decision and the content-addressed response. */
            tx = reader_text(st->rd, &realize_id, 0);
            tl = tx ? strlen(tx) : 0;
        }
        int echo_skip = !local_value && lp_program_is_prompt_echo(req->prompt_text, req->prompt_len, tx, tl, sel.kind == P_FOLLOW);
        /* A verified scalar is typed by the producing operation. Its same
         * bytes can independently be a lexical tuple in another record. */
        if (!echo_skip && sel.kind!=P_COMPUTED && lp_program_is_lexical_tuple_id(st, hw, &sel.id)) echo_skip = 1;
        if (!echo_skip && lp_program_is_raw_uri_artifact(tx, tl, req->prompt_text, req->prompt_len)) echo_skip = 1;
        if (echo_skip) {
            free(tx);
            if (local_value) {
                disposition = "abstained: the bound participant is ineligible for realization";
                break;
            }
            bool fresh;
            lp_idmap_put(skipped,&sel.id,&fresh);
            if (fresh) step--;
            continue;
        }
        if (nemit > 0 && fw.combine_clauses && sel.kind == P_CHAIN && tx && tl > 0) {
            const Cell *cx = cell_find(&fd, &sel.id);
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
                size_t capacity=strlen(via_tx)+strlen(rel_tx)+strlen(tx)+sizeof(" (): ");
                char *clause=xrealloc(NULL,capacity);
                if (lp_program_format_claim_clause(via_tx,rel_tx,tx,clause,capacity)) {
                    free(tx);
                    tx=clause;
                } else free(clause);
                free(via_tx);
                free(rel_tx);
            }
        }
        /* Realization may have fetched text. Check before publishing the
         * step to the caller, its receipt or the witness pipeline. */
        if (envelope_hit(st)) { free(tx); break; }
        size_t at = outn;
        lp_program_append_out(&out_buf, &outn, tx, sel.kind == P_FOLLOW, fw.combine_clauses);
        const char *skind = sel.kind == P_COMPUTED ? "computed" : sel.kind == P_BOUND ? "bound" : sel.kind == P_FOLLOW ? "follows" : sel.kind == P_SHAPE ? "like" : "answers";
        if (st->trace_out) fprintf(st->trace_out, "STEP %-3d   %s \"%s\"   grounds %.2f, continuity %d, confidence %.3f\n",
                                   step + 1, skind, tx, sel.grounds / 1000.0, sel.cont, sel.conf);
        const Cell *scx = local_value ? NULL : cell_find(&fd, &sel.id);
        lp_id attribution = sel.kind == P_CHAIN ? lp_answer_attribution(scx, sel.chain_claim) : (lp_id){{0}};
        if (req->receipt_out) {
            const lp_id *claim = lp_id_eq(&attribution, &(lp_id){{0}}) ? NULL : &attribution;
            receipt_step(req->receipt_out, step + 1, skind, &sel, claim, &attribution, scx, out_buf + at);
        }
        if (req->on_step)
            lp_push(&pending, ((PendingStep){at, outn, skind, sel.cont, sel.grounds / 1000.0, sel.conf}));
        free(tx);

        conf_sum += sel.conf;
        lp_push(&st->emitted_claims, attribution);
        lp_id binding = scx && lp_id_eq(&attribution,&scx->evidence) ? scx->binding_claim : (lp_id){{0}};
        lp_push(&st->binding_claims, binding);
        lp_push(&st->emitted, sel.id);
        nemit++;
        /* Each continuation must still contain its original anchor and
         * all emitted successors. A shorter suffix could change paths. */
        ordered_first=lp_verified_follow(&sel) ? st->ntraj-sel.cont : -1;
        lp_push(&st->traj,sel.id);
        st->ntraj++;
        pass_add(st, &sel.id);
        {
            double v_sel[LP_NOVELTY_DIM];
            if (lp_program_build_prop_novelty_vec(st, &fd, &sel, v_sel))
                lp_program_novelty_qr_append(basis_raw, basis_Q, &n_basis, v_sel);
        }
        size_t n_sel_sub = st->rd && sel.kind!=P_COMPUTED ? reader_parts(st->rd, &sel.id, NULL, 0) : 0;
        lp_vec_reserve(&st->emitted_parts,n_sel_sub);
        lp_id *sel_sub=st->emitted_parts.v;
        if (n_sel_sub) n_sel_sub=reader_parts(st->rd,&sel.id,sel_sub,n_sel_sub);
        for (size_t sk=0;sk<n_sel_sub;sk++)
            if (lp_tier0_codepoint(T0,&sel_sub[sk])<0) pass_add(st,&sel_sub[sk]);
        st->work.tokens_out = (uint32_t)nemit;

        int stopped = 0;
        for (int s = 0; s < req->nstop_sequences && !stopped; s++) {
            const char *ss = req->stop_sequences[s];
            if (!ss || !*ss) continue;
            char *hit = strstr(out_buf, ss);
            if (hit) { *hit = 0; outn = (size_t)(hit - out_buf); stopped = 1; }
        }
        int curated_hit = 0;
        if (!stopped && step == 0 && nt == 1 && fw.fact <= 1.0 && st->pg &&
            !lp_id_eq(&attribution, &(lp_id){{0}}) && require_probes(st,1)) {
            Args fact={0};
            arg_ids(&fact,&attribution,1);
            if (st->witness_scoped) arg_ids(&fact,st->witness_scope,(size_t)st->nwitness_scope);
            else arg_null(&fact);
            PGresult *votes=call_st(st,LP_SQL_FACT_TESTIMONY,&fact);
            for (int aj=0;aj<PQntuples(votes) && !curated_hit;aj++) {
                if (col_f64(votes,aj,2)<fw.fact) continue;
                double games=col_f64(votes,aj,0);
                if (games>0.0 && col_f64(votes,aj,1)/games<=0.5) continue;
                curated_hit=1;
            }
            PQclear(votes); args_free(&fact);
        }

        Bits open_before = st->open;
        /* Walks and neighboring words affect order, never the set of
         * obligations discharged by a different claim. A continuation
         * proves only the prompt positions in its matched suffix. */
        Bits discharged = sel.by[CH_STRAND];
        if (sel.kind == P_CHAIN && scx && lp_id_eq(&attribution,&scx->evidence)) {
            discharged = scx->evidence_support;
            bit_intersect(st->pool,&discharged,&scx->direct_support);
        } else if (sel.kind == P_FOLLOW) {
            discharged=lp_follow_positions(st,st->ntraj-1,sel.cont);
        }
        if (coord_single_clause) bit_intersect(st->pool,&discharged,&clause_operands);
        bit_clear(st->pool,&st->open,&discharged);

        double rem = lp_obligation_mass(st, &st->open, &st->open);
        Bits rem_operand_anchors = st->open;
        bit_intersect(st->pool, &rem_operand_anchors, prompt_was_coordinated ? &init_operand_mask : &anchor_mask);
        int open_anchors = bit_count_and(&rem_operand_anchors, &rem_operand_anchors);
        if (req->receipt_out)
            lp_program_receipt_obligations(req->receipt_out, step + 1, st, &open_before,
                                           &anchor_mask, &content_mask, scx, &sel,
                                           coord_single_clause, curated_hit, rem, owed0);
        /* Coverage is a property of the selected steps, independent of
         * why selection ends. FOLLOW may continue past sufficient coverage.
         * A trust threshold cannot answer a missing operand. */
        answer_ready = lp_program_should_stop_enough(0, bit_any(&anchor_mask), rem, owed0, fw.enough, open_anchors);
        if (stopped) { disposition = "stopped: stop sequence reached"; break; }
        if (sel.kind==P_COMPUTED) {
            disposition=answer_ready?"complete: computed under witnessed operations":
                "abstained: operation left required obligations open";
            break;
        }
        if (sel.kind == P_BOUND) {
            /* A projected participant is the only proposal in this branch.
             * Re-emitting it cannot discharge an independent clause. */
            disposition = answer_ready
                ? "complete: projected the requested participant from an attested construction"
                : "abstained: participant binding left required obligations open";
            break;
        }
        if (answer_ready && curated_hit) {
            disposition = "complete: curated fact at firmware trust threshold";
            break;
        }
        if (answer_ready) {
            disposition = bit_any(&st->open)
                ? "complete: what is still owed is within what the firmware leaves open"
                : "complete: every obligation is grounded";
            if (sel.kind != P_FOLLOW || (!fw.combine_clauses && !bit_any(&st->open))) break;
        }

        /* Forward 20.12: advance directly over the in-memory working frontier fd when remaining open operand anchors
         * already have grounded answer cells in fd; perform SQL RECOUPLE only when new external coupling is needed. */
        int open_in_fd = open_anchors > 0 && open_anchors_covered_in_field(st, &fd, hw, &rem_operand_anchors, st->emitted.v, nemit, skipped);
        step_in_memory_frontier = open_in_fd;
        if (!open_in_fd && step + 1 < budget && !envelope_hit(st) && bit_count_and(&st->open, &st->open) > 0) {
            lp_idmap *keys=lp_idmap_new();
            lp_idmap_put(keys,&sel.id,NULL);
            for (size_t sk=0;sk<n_sel_sub;sk++) {
                if (lp_tier0_codepoint(T0,&sel_sub[sk])<0) lp_idmap_put(keys,&sel_sub[sk],NULL);
            }
            size_t nrk=lp_idmap_count(keys);
            int before_n=fd.n;
            for (size_t at=0;at<nrk;) {
                size_t len=nrk-at;
                if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
                if (!require_probes(st,1)) break;
                int *rocc=lp_alloc(len*sizeof *rocc);
                for (size_t j=0;j<len;j++) rocc[j]=-2;
                couple(st,&fd,lp_idmap_keys(keys)+at,(int)len,rocc,R_DISCOURSE,NULL,0);
                lp_free(rocc);
                at+=len;
            }
            lp_idmap_free(keys);
            lp_spectral_field_build(st, &fd);
            if (st->trace_out)
                fprintf(st->trace_out, "RECOUPLE   step %d -> frontier %d (%+d)\n", step + 1, fd.n, fd.n - before_n);
        }
    }
    free(projection.prior_answer);
    out->operation_claims=projection.operation_claims;
    lp_free(early_next);
    lp_idmap_free(skipped); lp_idmap_free(distances);
    free(basis_raw);
    free(basis_Q);
    if (st->path_error || st->spectral_error) {
        lp_vec_free(&pending);
        if (st->spectral_error) snprintf(out->error,sizeof out->error,"spectral field failed (%d)",st->spectral_error);
        else snprintf(out->error,sizeof out->error,"invalid observation path or run overflow");
        free(out_buf); free(bind); field_free(&fd); reader_free(st->rd);
        if (owns_pg) PQfinish(pg);
        state_free(st); lp_text_free(c);
        out->exit_code=1;
        return 1;
    }
    if (envelope_hit(st)) {
        st->work.truncated = 1;
        int reason = lp_work_exceeded(st->envelope, &st->work);
        if (reason != LP_LIMIT_NONE) st->work.exhausted_reason = reason;
        disposition = "truncated: compute envelope exhausted";
    } else if (nemit && !answer_ready) {
        if (nemit >= max_emit_eff) {
            st->work.truncated = 1;
            st->work.exhausted_reason = LP_LIMIT_TOKENS_OUT;
            disposition = "truncated: emission budget exhausted with open obligations";
        } else {
            disposition = "abstained: selected evidence left required obligations open";
        }
    }
    /* The receipt can retain diagnostic steps. A partially evaluated prefix
     * must never become an answer, an attribution or learned testimony. */
    if (st->work.truncated) {
        if (st->work.exhausted_reason == LP_LIMIT_WALL_US)
            disposition = "truncated: wall deadline exceeded";
        else if (strncmp(disposition, "truncated:", 10))
            disposition = "truncated: required evidence incomplete";
    }
    if (st->work.truncated || (nemit && (!answer_ready || !outn))) {
        out_buf[0] = 0; outn = 0; nemit = 0;
    }
    for (size_t i = 0; i < pending.n && i < (size_t)nemit; i++) {
        const PendingStep *p = pending.v + i;
        if (p->begin >= outn) break;
        size_t end = p->end < outn ? p->end : outn;
        char saved = out_buf[end];
        out_buf[end] = 0;
        req->on_step(req->on_step_ctx, (int)i + 1, p->kind, &st->emitted.v[i],
                     out_buf + p->begin, p->grounds, p->continuity, p->confidence);
        out_buf[end] = saved;
    }
    lp_vec_free(&pending);
    if (st->trace_out) fprintf(st->trace_out, "REALIZE    \"%s\"\n           %s\n", out_buf, disposition);

    {
        lp_id *parts=lp_alloc(((size_t)nemit+2)*sizeof *parts); size_t np = 0;
        parts[np++] = st->program_id;
        for (int i = 0; i < nemit; i++) parts[np++] = st->emitted.v[i];
        parts[np++] = entity_named(st->c, disposition, NULL, 0, NULL).id;
        lp_id decision_id; lp_id_compose(parts, np, &decision_id);
        lp_free(parts);
        out->decision_id = decision_id;
        receipt_realize(req->receipt_out, &fw.id.image_id, &st->program_id, &decision_id, out_buf, disposition);
    }

    Ref resp={0};
    if (outn > 0) {
        resp=text_ref(CTX[0], (const uint8_t *)out_buf, outn);
        out->response_id=resp.id;
    }

    if (st->work.truncated) {
        if (st->trace_out) fprintf(st->trace_out, "WITNESS    incomplete turn, nothing admitted\n");
        receipt_unwitnessed(req->receipt_out, NULL, 0, disposition);
    } else if (!req->read_only && outn && (st->pg || conninfo)) {
        Ref lap = text_ref(CTX[0], (const uint8_t *)responder, strlen(responder));
        LoadStats ls = { 0 }; lp_id turn = { 0 };
        if (turn_witness(st->pg, conninfo, who, lap, handle, pr, resp, ordinal, &ls, &turn)) {
            free(out_buf); free(bind); field_free(&fd); reader_free(st->rd);
            if (owns_pg) PQfinish(pg); state_free(st); lp_text_free(c);
            out->exit_code = 1; return 1;
        }
        TABLE_EACH(x) x->keep = 0;
        st->admitted = ls.ent_rows;
        out->response_id = resp.id;
        out->turn_id = turn;
        lp_program_history_admit(st,req,resp.id,out_buf,outn);
        if (st->trace_out) {
            char ti[33]; lp_id_hex(&turn, ti);
            fprintf(st->trace_out, "WITNESS    turn %s, at %d in the session: %llu entities new, the user's [session, turn] and %s's [response, prompt]\n",
                    ti, ordinal, (unsigned long long)ls.ent_rows, responder);
        }
        receipt_witnessed(req->receipt_out, &turn, &resp.id, ordinal, (unsigned long long)ls.ent_rows);
    } else if (!req->read_only && !outn && (st->pg || conninfo)) {
        File pf; memset(&pf, 0, sizeof pf);
        pf.path = "the prompt"; pf.witness = who; pf.trust = 0.0; pf.trunk = pr;
        LoadStats ls = { 0 };
        int prc = (st->pg && lp_stage_publish_fast(st->pg, NULL, NULL, 0, &pf, 1, &ls) == 0) ? 0
            : (load(conninfo, 1, &pf, 1, &ls) || merge(conninfo, 1, &ls));
        if (prc) {
            free(out_buf); free(bind); field_free(&fd); reader_free(st->rd);
            if (owns_pg) PQfinish(pg); state_free(st); lp_text_free(c);
            out->exit_code = 1; return 1;
        }
        TABLE_EACH(x) x->keep = 0;
        st->admitted = ls.ent_rows;
        if (st->trace_out) fprintf(st->trace_out, "WITNESS    nothing emitted: prompt admitted (%llu entities new)\n", (unsigned long long)ls.ent_rows);
        receipt_unwitnessed(req->receipt_out, NULL, 0, "nothing emitted: nothing to witness");
    } else if (st->trace_out || req->receipt_out) {
        const char *why = req->read_only ? "a read: nothing is witnessed" : "nothing emitted: nothing to witness";
        if (st->trace_out) fprintf(st->trace_out, "WITNESS    %s\n", why);
        receipt_unwitnessed(req->receipt_out, NULL, 0, why);
    }

    st->work.wall_us = (uint64_t)((now() - T) * 1e6);
    out->work = st->work;
    out->text = out_buf;
    out->text_len = outn;
    snprintf(out->disposition, sizeof out->disposition, "%s", disposition);
    if (nemit > 0) {
        out->emitted = malloc(sizeof(lp_id) * (size_t)nemit);
        memcpy(out->emitted, st->emitted.v, sizeof(lp_id) * (size_t)nemit);
        out->emitted_claims = malloc(sizeof(lp_id) * (size_t)nemit);
        memcpy(out->emitted_claims, st->emitted_claims.v, sizeof(lp_id) * (size_t)nemit);
        out->binding_claims = malloc(sizeof(lp_id) * (size_t)nemit);
        memcpy(out->binding_claims, st->binding_claims.v, sizeof(lp_id) * (size_t)nemit);
        out->n_emitted = nemit;
        out->mean_confidence = conf_sum / nemit;
    }

    if (st->trace_out) {
        fprintf(st->trace_out, "\n%llu round trips, %llu for text   total %.1f ms\n",
                (unsigned long long)st->trips, (unsigned long long)reader_trips(st->rd), (now() - T) * 1000);
    }

    field_free(&fd); free(bind); reader_free(st->rd);
    if (owns_pg) PQfinish(pg);
    state_free(st); lp_text_free(c);
    out->exit_code = 0;
    #undef fw
    return 0;
}

int lp_forward_execute(const LpForwardRequest *req, LpForwardResult *out){
    if (!req || !out || !req->fw) return 2;
    Firmware *fw_heap = malloc(sizeof *fw_heap);
    if (!fw_heap) {
        memset(out, 0, sizeof *out);
        snprintf(out->error, sizeof out->error, "out of memory allocating firmware");
        out->exit_code = 1;
        return 1;
    }
    *fw_heap = *req->fw;
    int rc = lp_forward_execute_impl(req, out, fw_heap);
    free(fw_heap);
    return rc;
}

void lp_forward_result_free(LpForwardResult *out){
    if (!out) return;
    free(out->text);
    free(out->emitted);
    free(out->emitted_claims);
    free(out->binding_claims);
    lp_vec_free(&out->operation_claims);
    free(out->patched_code);
    memset(out, 0, sizeof *out);
}
