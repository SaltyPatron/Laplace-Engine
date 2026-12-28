/* The forward program: one stateful program answers a turn of a session (Sequence: Forward, Sessions). */
#include "program_stages.h"
#include "program_evidence.h"
#include "ooda.h"
#include "chess/chess_ooda.h"
#include <unicode/uchar.h>

int lp_program_cli_times = 0;

static const char *RK[R_KINDS] = { "strand", "follows", "discourse", "reached", "containment", "a later layer" };

#define session_handle lp_program_session_handle
#define session_turns lp_program_session_turns
#define receipt_resolve lp_program_receipt_resolve
#define receipt_realize lp_program_receipt_realize
#define compute_program_id lp_program_compute_program_id

static int allow_reader_probe(void *context){ return require_probes((State *)context,1); }

/* Read both endpoints on the turn's backend. Never reset a shared connection's counters. */
static int scan_snapshot(PGconn *pg, uint64_t counts[5]){
    Args args = {0};
    PGresult *rows = db_call_try(pg, LP_SQL_SCAN_COUNTERS, &args, NULL, 0);
    args_free(&args);
    int ok = rows && PQntuples(rows)==1 && PQnfields(rows)==5;
    for (int k=0; ok && k<5; ++k) {
        ok = PQfformat(rows,k)==1 && PQgetlength(rows,0,k)==8;
        if (ok) counts[k] = (uint64_t)col_i64(rows,0,k);
    }
    if (rows) PQclear(rows);
    return ok;
}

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
        if(fw.discovery_rounds && req->experiment_scope && req->verify_cmd &&
           !req->code_text && !req->code_path){
            fw.discover=1;
            fw.ooda_rounds=fw.discovery_rounds;
        }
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
            .min_trust=req->min_trust,
            .witness_scope = req->witness_scope, .nwitness_scope = req->nwitness_scope,
            .witness_scoped = req->witness_scoped,
            .code_path = req->code_path, .code_text = req->code_text, .code_len = req->code_len,
            .lang = req->code_lang, .verify_cmd = req->verify_cmd, .session = req->session,
            .user = req->user, .receipt_out = req->receipt_out, .max_rounds = eff_rounds, .write_file = req->write_file, .read_only = req->read_only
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
        if(fw_ptr->discover){
            /* An external verifier attests the candidate. Its diagnostic
             * stream is neither a realization nor a substitute answer. */
            if(!orc && ores.verified && out->patched_code){
                out->text=malloc(out->patched_len+1);
                if(!out->text){perror("discovery realization");exit(2);}
                memcpy(out->text,out->patched_code,out->patched_len);
                out->text[out->patched_len]=0;
                out->text_len=out->patched_len;
            }else{
                out->text=strdup("");
                out->response_id=(lp_id){{0}};
            }
        }else{
            out->text = ores.verifier_log ? ores.verifier_log : strdup(ores.disposition);
            out->text_len = out->text ? strlen(out->text) : 0;
            ores.verifier_log = NULL;
        }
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
    uint64_t pg_sc0[5] = {0};
    int have_pg_sc0 = 0;
    if (pg && (req->receipt_out || req->trace_out)) {
        Args hca = {0};
        PGresult *hcr = db_call_try(pg, LP_SQL_HAS_SCAN_COUNTERS, &hca, NULL, 0);
        args_free(&hca);
        int valid = hcr && PQntuples(hcr)==1 && PQnfields(hcr)==1 &&
                    PQfformat(hcr,0)==1 && PQgetlength(hcr,0,0)==1;
        out->pg_scan_status = valid ? "unavailable" : "probe_failed";
        if (valid && col_bool(hcr,0,0)) {
            have_pg_sc0 = scan_snapshot(pg,pg_sc0);
            out->pg_scan_status = "read_failed";
        }
        if (hcr) PQclear(hcr);
    }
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
    size_t nprior_ring1 = 0;
    for (size_t i = 0; i < req->nprior_messages; i++) {
        uint8_t r = req->prior_messages[i].ring ? req->prior_messages[i].ring : LP_RING_USER;
        if (r != LP_RING_OBSERVED) nprior_ring1++;
    }
    if (st->pg && (!req->read_only || (req->session && *req->session && strcmp(req->session, "stateless")))) {
        Claim *tc = session_turns(st->pg, &fw, &handle.id, &nturn, &ordinal);
        st->trips++; st->work.db_probes++;
        /* Framing (including a system prompt) and Ring-2 attachments are not
         * Ring-1 dialogue history. Append stored Ring-1 turns whenever the
         * caller did not supply inline Ring-1 history. */
        if (!nprior_ring1 && nturn > 0) {
            st->stored_start=st->disc.n;
            size_t assistant_cap = 0;
            uint64_t before = reader_trips(st->rd);
            lp_id *turns = lp_alloc((size_t)nturn * sizeof *turns);
            int npair = 0;
            for (int i = 0; i < nturn; i++)
                if (tc[i].np == 2) turns[npair++] = tc[i].part[1];
            if (npair > 0) reader_prefetch_direct(st->rd, turns, (size_t)npair);
            lp_free(turns);
            uint64_t trips = reader_trips(st->rd) - before;
            st->trips += trips;
            st->work.db_probes += trips;
            for (int i = 0; i < nturn; i++) {
                if (tc[i].np == 3) {
                    /* Prompt-only user observation turn [handle, who, pr]. */
                    lp_vec_reserve(&st->disc, st->disc.n + 1);
                    st->disc.v[st->disc.n++] = tc[i].part[2];
                    lp_reserve((void **)&st->stored_assistant, &assistant_cap, st->stored_count + 1, 1);
                    st->stored_assistant[st->stored_count++] = 0;
                    continue;
                }
                const lp_id *turn = &tc[i].part[1];
                size_t parts = reader_parts(st->rd, turn, NULL, 0);
                if (parts != 2) {
                    snprintf(out->error, sizeof out->error, "turn: stored turn %d has %zu constituents, expected prompt and response", tc[i].position, parts);
                    free(tc); reader_free(st->rd); if (owns_pg) PQfinish(pg); state_free(st); lp_text_free(c);
                    out->exit_code = 2; return 2;
                }
                lp_vec_reserve(&st->disc, st->disc.n + parts);
                st->disc.n += reader_parts(st->rd, turn, st->disc.v + st->disc.n, parts);
                lp_reserve((void **)&st->stored_assistant, &assistant_cap, st->stored_count + parts, 1);
                st->stored_assistant[st->stored_count++] = 0;
                st->stored_assistant[st->stored_count++] = 1;
            }
        }
        free(tc);
    }
    if (nturn==0 && nprior_ring1>0) {
        size_t turns=0;
        for (size_t i=0;i<req->nprior_messages;i++) {
            uint8_t r = req->prior_messages[i].ring ? req->prior_messages[i].ring : LP_RING_USER;
            if (r != LP_RING_OBSERVED && !req->prior_messages[i].assistant) turns++;
        }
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
    lp_program_predicate_obligations(st, lp_highway_map(NULL));
    lp_program_index_occurrences(st);
    lp_vec_reserve(&st->traj, (size_t)st->nocc+1);
    memcpy(st->traj.v, st->occ, sizeof(lp_id) * (size_t)st->nocc);
    st->traj.n = (size_t)st->nocc;
    st->ntraj = st->nocc;

    int nemit = 0;
    char *out_buf = calloc(1, 1); size_t outn = 0;
    const char *disposition = "nothing responds";
    Field fd = { 0 }; Curve *near = NULL; int nnear = 0;

    FrameProjection projection={0};
    if(fw.discover || (fw.discovery_rounds && req->experiment_scope))
        projection=lp_program_discover(st,req);
    if(!projection.active && !envelope_hit(st)) projection=lp_internal_prepare(&internal,st,req);
    int ungrounded_oov = 0;
    int scan_coverage=INT_MAX;
    JointPlan plan={.first=-1};
    ForwardHolders initial={0}, phrases={0};
    lp_idmap *uniq = NULL;
    int *hub = NULL;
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
        uniq = lp_idmap_new();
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
        int ndisc_keys = nb - before_discourse;
        LpPostingStats *disc_stats = NULL;
        if (!st->witness_scoped && ndisc_keys > 0 && require_probes(st, 1)) {
            disc_stats = lp_zalloc((size_t)ndisc_keys * sizeof *disc_stats);
            for (int off = 0; off < ndisc_keys; ) {
                int chunk = ndisc_keys - off;
                if (chunk > DB_ID_WINDOW) chunk = DB_ID_WINDOW;
                posting_stats_of(st->pg, bkeys + before_discourse + off, chunk, NULL, NULL, disc_stats + off);
                st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)chunk;
                off += chunk;
            }
        }

        hub = lp_zalloc((size_t)(nb ? nb * 2 : 2) * sizeof(int));
        double t_holders=now();
        /* Query-conditioned coupling: when the prompt has higher-information anchors,
         * do NOT dump unbounded single-key claim stars for high-df non-anchor operator
         * tokens (e.g. 'a' with 137k foreign deprel claims). They remain bound through
         * verified multi-token prompt windows (st->spans), anchor-incident claims
         * (e.g. [a, det, dog], [is, cop, dog]), and lexical sense recovery (fw->id.up).
         * Mark conditioned keys honestly as saturated in hub[] and the receipt. */
        double q_mean_r = lp_mean_composed_role(st);
        int q_n_anchors = 0;
        int64_t min_anc_df = INT64_MAX;
        for (int i = 0; i < st->nocc; i++) {
            if (st->composed[i] && bit_test(&st->open, i) &&
                !(st->polarity[i] < 0 && lp_is_negate_op_occ(st, i)) &&
                lp_is_anchor_occ(st, i, q_mean_r)) {
                q_n_anchors++;
                if (st->df_ready && st->df_exact[i] > 0 && st->df_exact[i] < min_anc_df)
                    min_anc_df = st->df_exact[i];
            }
        }
        int has_selective_anchor = (q_n_anchors >= 2 && min_anc_df > 0 && min_anc_df <= (int64_t)fw.fan);
        lp_id *probe_keys = lp_alloc((size_t)(nb ? nb : 1) * sizeof *probe_keys);
        int *probe_map = lp_alloc((size_t)(nb ? nb : 1) * sizeof *probe_map);
        int nprobe = 0;
        for (int k = 0; k < nb; k++) {
            int raw_o = bocc[k];
            int occ = -1;
            int is_case = 0;
            if (raw_o >= 0 && raw_o < st->nocc) occ = raw_o;
            else if (raw_o <= -case_slot_base(st)) {
                int vo = -(raw_o + case_slot_base(st));
                if (vo >= 0 && vo < st->nocc) { occ = vo; is_case = 1; }
            }
            int defer_aux = 0;
            if (!st->witness_scoped && q_n_anchors >= 1 && occ >= 0) {
                int64_t eff_df = is_case ? st->df[occ] : st->df_exact[occ];
                if (!lp_is_anchor_occ(st, occ, q_mean_r)) {
                    if (eff_df > (int64_t)fw.fan) defer_aux = 1;
                } else if (st->polarity[occ] >= 0 && has_selective_anchor && eff_df > (int64_t)fw.fan * 2 && eff_df > min_anc_df * 4) {
                    /* Set-theoretic anchor hub deferral: when a strictly more
                     * selective anchor (df <= fw.fan) is probed exhaustively,
                     * every claim linking it to this mega-hub (e.g. a year
                     * numeral "2010" with 86K claims) already arrives from the
                     * selective anchor's star, while hub-hub pairs intersect
                     * positively via lp_joint_paths. */
                    defer_aux = 1;
                }
            } else if (!st->witness_scoped && raw_o == -2 && disc_stats) {
                int64_t d_df = disc_stats[k - before_discourse].df;
                if (d_df > (int64_t)fw.fan) defer_aux = 1;
            }
            if (defer_aux) {
                /* 2 = query-conditioned deferral (distinct from 1 = DB claim truncation):
                 * allows lexical sense recovery (fw->id.up) and honest receipt reporting
                 * without invalidating lp_layer_predicate_ends over probed anchors. */
                hub[2 * k] = 2;
                hub[2 * k + 1] = 2;
            } else {
                probe_keys[nprobe] = bkeys[k];
                probe_map[nprobe++] = k;
            }
        }
        lp_free(disc_stats);
        int *phub = lp_zalloc((size_t)(nprobe ? nprobe * 2 : 2) * sizeof(int));
        initial=forward_holders(st->pg,probe_keys,nprobe,fw.fan,
            st->witness_scope,st->nwitness_scope,st->witness_scoped,phub,3,program_form(&fw));
        for (int p = 0; p < nprobe; p++) {
            hub[2 * probe_map[p]] = phub[2 * p];
            hub[2 * probe_map[p] + 1] = phub[2 * p + 1];
        }
        for (int r = 0; r < initial.n; r++) {
            if (initial.rows[r].src >= 0 && initial.rows[r].src < nprobe)
                initial.rows[r].src = probe_map[initial.rows[r].src];
        }
        lp_free(phub); lp_free(probe_map); lp_free(probe_keys);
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
                st->witness_scope,st->nwitness_scope,st->witness_scoped,hub+2*nb,3,program_form(&fw));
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
        /* Propagate claim-saturation and query-conditioned deferral onto cells
         * created during COUPLE (e.g. a capitalized auxiliary linking to its
         * deferred lowercase hub) so later LAYER rounds never defeat deferral. */
        bkeys = lp_idmap_keys(uniq);
        for (int k = 0; k < nb; k++) {
            if (hub[2 * k] > 0) {
                Cell *hx = cell_find(&fd, &bkeys[k]);
                if (hx) hx->hub = 1;
            }
        }
        if (fw.evidence_layers && !projection.active && !plan.impossible && !envelope_hit(st))
            st->predicate_ends=lp_layer_predicate_ends(st,uniq,hub,hh,nh);
        lp_free(seq_of);
        lp_free(bocc);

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
            fprintf(st->trace_out, "           obligations:");
            for (int i = 0; i < st->nocc; i++) {
                if (st->composed[i]) {
                    if (st->prompt_text && st->occ_len[i] > 0 && st->occ_off[i] + st->occ_len[i] <= st->prompt_len) {
                        fprintf(st->trace_out, " %.*s%s(%.2f)", (int)st->occ_len[i],
                                (const char *)(st->prompt_text + st->occ_off[i]),
                                (bit_word(&st->open, i >> 6) >> (i & 63)) & 1 ? "" : "~", st->role[i]);
                    } else {
                        char tx[33];
                        id_text(&st->occ[i],tx);
                        fprintf(st->trace_out, " %s%s(%.2f)", tx, (bit_word(&st->open, i >> 6) >> (i & 63)) & 1 ? "" : "~", st->role[i]);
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
        if (projection.active && !projection.reason) {
            projection.proposal.grounds=lp_owed(st,&projection.proposal.by[CH_STRAND],&st->open);
            out->ring2_tainted = projection.ring2_tainted;
            out->ring2_source_id = projection.ring2_source_id;
        }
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
    }

    double t_fol0 = now();
    Bind *bind = calloc((size_t)st->nocc + 1, sizeof(Bind));
    for (int i = 0; i <= st->nocc; i++) bind[i].choice = -1;
    lp_idmap *skipped = lp_idmap_new();
    lp_idmap *distances = lp_idmap_sized(sizeof(double));
    for (int i = 0; i < nnear; i++) {
        bool fresh;
        double *d = lp_idmap_get(distances, &near[i].id, &fresh);
        if (fresh || near[i].d < *d) *d = near[i].d;
        free(near[i].v);
    }
    free(near);

    const lp_highway *hw = lp_highway_map(NULL);
    PlanState ps = {
        .st = st, .req = req, .fd = &fd, .hw = hw,
        .form_rows=initial.rows, .nform_rows=initial.n+phrases.n,
        .projection = &projection, .plan = &plan, .skipped = skipped, .distances = distances,
        .bind = bind, .centre = lp_alloc((size_t)st->nocc * sizeof(lp_id)),
        .ungrounded_oov = ungrounded_oov, .scan_coverage = scan_coverage,
        .max_emit_eff = max_emit_eff, .mean_role = lp_mean_composed_role(st),
        .early_next = plan.next, .early_first = plan.first, .early_count = plan.count,
        .t_sc0 = t_fol0,
    };
    lp_program_planner_run(&internal, &ps,
                           !projection.active && !ungrounded_oov && !plan.impossible,
                           !projection.active && !envelope_hit(st),
                           want_times);
    if (!projection.active && !ungrounded_oov && !envelope_hit(st)) {
        FrameProjection af = lp_program_apply_from_field(&internal, st, req, &fd);
        if (af.active) projection = af;
    }
    double t_sc1 = now();
    lp_program_receipt_frontier(req->receipt_out, st, &fd, hw, bind);
    if (want_times && st->trace_out)
        fprintf(st->trace_out, "[TIME] follows+orient=%.1fms scan=%.1fms\n",
                (ps.t_sc0 - t_fol0) * 1000.0, (t_sc1 - ps.t_sc0) * 1000.0);
    if (st->trace_out) fprintf(st->trace_out, "COMPOSE    a frontier of %d\n", fd.n);

    disposition = ungrounded_oov ? "abstained: unknown entity in prompt has no grounding in substrate" : (ps.nbound || fd.n) ? "unresolved" : (st->refused && !fd.n) ? "refused: blocked by active firmware policy" : ps.capped ? "resource-bounded: no joint binding among the candidates weighed" : "unresolved: nothing responds in scope";
    int budget = ungrounded_oov ? 0 : max_emit_eff;
    if (plan.impossible) { disposition = no_joint; budget = 0; }
    if (projection.active) {
        if (projection.reason) { budget = 0; disposition = projection.reason; }
        else budget = max_emit_eff;
    }

    StepState ss = {
        .st = st, .req = req, .fd = &fd, .hw = hw, .fw_ptr = fw_ptr,
        .projection = &projection, .bind = bind, .skipped = skipped, .distances = distances,
        .init_operand_mask = ps.init_operand_mask, .shared = ps.shared,
        .prompt_was_coordinated = ps.prompt_was_coordinated,
        .early_next = ps.early_next, .early_first = ps.early_first, .early_count = ps.early_count,
        .nambig = ps.nambig, .ncentre = ps.ncentre, .max_emit_eff = max_emit_eff,
        .budget = budget, .want_times = want_times,
        .out_buf = out_buf, .outn = outn,
        .disposition = disposition, .no_joint = no_joint,
        .owed0 = lp_obligation_mass(st, &st->open, &st->open),
        .basis_raw = calloc(LP_NOVELTY_DIM * LP_NOVELTY_DIM, sizeof(double)),
        .basis_Q = calloc(LP_NOVELTY_DIM * LP_NOVELTY_DIM, sizeof(double)),
        .ordered_first = -1,
        .planner = &ps,
        .internal = &internal,
    };
    Bits open_before_emit = st->open;
    int traj_before_emit = st->ntraj;
    size_t pass_before_emit = st->pass.n;
    for (; ss.step < ss.budget; ss.step++) {
        if (envelope_hit(st)) break;
        if (!lp_internal_step(&internal, &ss, req->receipt_out)) break;
    }
    /* If FOLLOWS only emitted non-content punctuation/whitespace and stalled without
     * grounding any content answer, skip those dead-end tokens and retry the already-
     * populated Plane-4 Field before falling back to Plane-2 DAG climbing. */
    if (ss.nemit > 0 && !ss.emitted_content && !ss.answer_ready &&
        !projection.active && !ungrounded_oov && !envelope_hit(st)) {
        for (size_t ek = 0; ek < st->emitted.n; ek++)
            lp_idmap_put(ss.skipped, &st->emitted.v[ek], NULL);
        st->open = open_before_emit;
        ss.nemit = 0;
        ss.outn = 0;
        if (ss.out_buf) ss.out_buf[0] = 0;
        st->emitted.n = 0;
        st->emitted_claims.n = 0;
        st->emitted_parts.n = 0;
        st->binding_claims.n = 0;
        st->traj.n = (size_t)traj_before_emit;
        st->ntraj = traj_before_emit;
        st->pass.n = pass_before_emit;
        ss.ordered_first = -1;
        ss.n_basis = 0;
        ss.step = 0;
        ss.disposition = "unresolved";
        for (; ss.step < ss.budget; ss.step++) {
            if (envelope_hit(st)) break;
            if (!lp_internal_step(&internal, &ss, req->receipt_out)) break;
        }
    }
    /* Plane-2 narrative fallback: ONLY when the Plane-4 attested forward pass emitted zero
     * grounded content answers (including when FOLLOWS emitted only discarded punctuation),
     * climb asymmetrically up the Merkle DAG (`laplace_above`) from the selective pivot anchor
     * to resolve multi-sentence narrative concordance. */
    if ((ss.nemit == 0 || (!ss.emitted_content && !ss.answer_ready)) && !projection.active && !ungrounded_oov && !envelope_hit(st) &&
        !st->witness_scoped && uniq && initial.rows && initial.n > 0) {
        Bits open_after_emit = st->open;
        st->open = open_before_emit;
        if (lp_program_couple_dag_context(st, &fd, uniq, hub, initial.rows, initial.n, req->receipt_out) > 0) {
            ss.nemit = 0;
            ss.outn = 0;
            if (ss.out_buf) ss.out_buf[0] = 0;
            st->emitted.n = 0;
            st->emitted_claims.n = 0;
            st->emitted_parts.n = 0;
            ss.step = 0;
            ss.budget = 1;
            ss.disposition = "unresolved";
            (void)lp_internal_step(&internal, &ss, req->receipt_out);
        } else {
            st->open = open_after_emit;
        }
    }
    if (st->predicate_ends) { lp_idmap_free(st->predicate_ends); st->predicate_ends = NULL; }
    lp_vec_free(&st->predicate_hits);
    lp_vec_free(&st->catalog);
    if (st->end_qualified) lp_idmap_free(st->end_qualified);
    if (hub) lp_free(hub);
    if (uniq) lp_idmap_free(uniq);
    forward_holders_free(&phrases); forward_holders_free(&initial);
    free(ps.R.cand); free(ps.R.first);
    lp_free(ps.centre);
    nemit = ss.nemit;
    out_buf = ss.out_buf;
    outn = ss.outn;
    disposition = ss.disposition;
    double conf_sum = ss.conf_sum;
    int answer_ready = ss.answer_ready;
    free(projection.prior_answer);
    out->operation_claims = projection.operation_claims;
    lp_free(ss.early_next);
    lp_idmap_free(skipped); lp_idmap_free(distances);
    free(ss.basis_raw);
    free(ss.basis_Q);
    if (st->path_error || st->spectral_error) {
        lp_vec_free(&ss.pending);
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
    if (nemit && outn > 0) {
        int any_non_ws = 0;
        for (size_t wp = 0; wp < outn; ) {
            uint32_t wcp = 0;
            if (!lp_utf8_next((const uint8_t *)out_buf, outn, &wp, &wcp)) { any_non_ws = 1; break; }
            if (!u_isUWhiteSpace((UChar32)wcp)) { any_non_ws = 1; break; }
        }
        if (!any_non_ws) {
            answer_ready = 0;
            disposition = "abstained: no grounded content token in realization";
        }
    }
    if (st->work.truncated || (nemit && (!answer_ready || !outn))) {
        out_buf[0] = 0; outn = 0; nemit = 0;
    }
    for (size_t i = 0; i < ss.pending.n && i < (size_t)nemit; i++) {
        const PendingStep *p = ss.pending.v + i;
        if (p->begin >= outn) break;
        size_t end = p->end < outn ? p->end : outn;
        char saved = out_buf[end];
        out_buf[end] = 0;
        req->on_step(req->on_step_ctx, (int)i + 1, p->kind, &st->emitted.v[i],
                     out_buf + p->begin, p->grounds, p->continuity, p->confidence);
        out_buf[end] = saved;
    }
    lp_vec_free(&ss.pending);
    if (st->trace_out) fprintf(st->trace_out, "REALIZE    \"%s\"\n           %s\n", out_buf, disposition);

    lp_id decision_id = {{0}};
    {
        lp_id *parts=lp_alloc(((size_t)nemit+2)*sizeof *parts); size_t np = 0;
        parts[np++] = st->program_id;
        for (int i = 0; i < nemit; i++) parts[np++] = st->emitted.v[i];
        parts[np++] = entity_named(st->c, disposition, NULL, 0, NULL).id;
        lp_id_compose(parts, np, &decision_id);
        lp_free(parts);
        out->decision_id = decision_id;
        receipt_realize(req->receipt_out, &fw.id.image_id, &st->program_id, &decision_id, out_buf, disposition);
    }

    Ref resp={0};
    if (outn > 0) {
        resp=text_ref(CTX[0], (const uint8_t *)out_buf, outn);
        out->response_id=resp.id;
    }

    WitnessState ws = {
        .st = st, .req = req, .out = out,
        .conninfo = conninfo, .responder = responder, .disposition = disposition,
        .who = who, .handle = handle, .pr = pr, .resp = resp,
        .decision_id = decision_id,
        .ordinal = ordinal, .out_buf = out_buf, .outn = outn,
    };
    /* Taint gate: Ring-2-derived outputs are read-only realizations and never
     * auto-witness untrusted claims onto the Ring-1 session trajectory. */
    if (lp_internal_witness(&internal, &ws, !st->work.truncated, !req->read_only && !out->ring2_tainted, req->receipt_out)) {
        free(out_buf); free(bind); field_free(&fd); reader_free(st->rd);
        if (owns_pg) PQfinish(pg); state_free(st); lp_text_free(c);
        out->exit_code = 1; return 1;
    }

    st->work.wall_us = (uint64_t)((now() - T) * 1e6);
    out->work = st->work;
    if (have_pg_sc0 && pg) {
        uint64_t end[5];
        if (scan_snapshot(pg,end)) {
            int reset = 0;
            for (int k=0; k<5; ++k) reset |= end[k]<pg_sc0[k];
            if (reset) out->pg_scan_status = "reset";
            else {
                out->pg_scan_status = "measured";
                out->pg_gin_scans = end[0]-pg_sc0[0];
                out->pg_postings_nominated = end[1]-pg_sc0[1];
                out->pg_heap_visited = end[2]-pg_sc0[2];
                out->pg_exact_pages = end[3]-pg_sc0[3];
                out->pg_lossy_pages = end[4]-pg_sc0[4];
            }
        }
    }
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
        uint64_t rendered=reader_render_trips(st->rd);
        uint64_t total=st->read_counts ? st->read_counts->probes-st->read_start.probes : st->work.db_probes;
        fprintf(st->trace_out, "\n%llu database probes, including %llu for paths and %llu for rendering   total %.1f ms\n",
                (unsigned long long)total, (unsigned long long)(reader_trips(st->rd)-rendered),
                (unsigned long long)rendered, (now() - T) * 1000);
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
