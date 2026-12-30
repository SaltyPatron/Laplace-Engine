/* Session turn witnessing, deterministic NDJSON receipts, and CLI commands (`laplace said`, `laplace turn`). */
#include "program_stages.h"
#include <unistd.h>
#include <inttypes.h>

Ref lp_program_session_handle(const char *user, const char *session, Ref *who){
    *who = text_ref(CTX[0], (const uint8_t *)user, strlen(user));
    Ref sname = text_ref(CTX[0], (const uint8_t *)session, strlen(session));
    Ref hp[2] = { *who, sname }; hp[0].said = hp[1].said = 0;
    return said_tuple(compose(hp, 2, (uint8_t)((who->tier > sname.tier ? who->tier : sname.tier) + 1)));
}

Claim *lp_program_session_turns(PGconn *pg, const Firmware *fw, const lp_id *handle, int *nturn, int *ordinal){
    int have[3] = { 2, 0, 0 }, n = 0, kept = 0;
    lp_id part[3] = { *handle, *handle, *handle };
    /* Session membership is an exact read. Ranking by confidence before
     * looking up positions can drop the most recent turn. */
    Claim *tc = claims_like(pg, part, have, -1, fw->k, &n, NULL);
    positions_of(pg, tc, n); lp_sort(tc, (size_t)n, sizeof(Claim), claim_by_position);
    *ordinal = 1;
    for (int i = 0; i < n; i++) {
        if ((tc[i].np != 2 && tc[i].np != 3) || memcmp(&tc[i].part[0], handle, 16)) continue;
        if (tc[i].position >= *ordinal) *ordinal = tc[i].position + 1;
        tc[kept++] = tc[i];
    }
    *nturn = kept; return tc;
}

static lp_id compose_turn_files(File *f, Ref who, Ref by, Ref handle, Ref pr, Ref resp, int ordinal){
    Ref tp[2] = { pr, resp }; tp[0].said = tp[1].said = 0;
    Ref turn = compose(tp, 2, ref_above(tp, 2));
    const lp_trust_class *uc = lp_trust_class_named("UserPromptContent"), *rc = lp_trust_class_named("ResponseContent");
    Ref p1[2] = { handle, turn }; p1[0].said = LP_SAID_TUPLE; p1[1].said = 0;
    Ref c1 = said_claim(compose(p1, 2, ref_above(p1, 2)));
    c1.outcome = (uint8_t)lp_outcome_of(1.0, &c1.spare); c1.position = (uint32_t)ordinal;
    Ref p2[2] = { resp, pr }; p2[0].said = p2[1].said = 0;
    Ref c2 = said_claim(compose(p2, 2, ref_above(p2, 2)));
    c2.outcome = (uint8_t)lp_outcome_of(1.0, &c2.spare);
    Ref u_tr[2] = { said_metadata(who), c1 }; Ref u_trunk = compose(u_tr, 2, ref_above(u_tr, 2));
    Ref r_tr[2] = { said_metadata(by), c2 }; Ref r_trunk = compose(r_tr, 2, ref_above(r_tr, 2));
    f[0].path = "the prompt"; f[0].witness = who; f[0].lineage = who; f[0].has_lineage = 1; f[0].trust = uc ? uc->prior : 0.3; f[0].trunk = u_trunk; f[0].file = u_trunk; f[0].has_file = 1;
    Event e1 = { .claim = c1.id, .witnessed = c1.id, .score = 1.0f, .enter_rating = 1500.0f, .position = (uint32_t)ordinal, .kind = EV_CLAIM }; ev_push(&f[0].ev, &e1);
    f[1].path = "the response"; f[1].witness = by; f[1].lineage = by; f[1].has_lineage = 1; f[1].trust = rc ? rc->prior : 0.2; f[1].trunk = r_trunk; f[1].file = r_trunk; f[1].has_file = 1;
    Event e2 = { .claim = c2.id, .witnessed = c2.id, .score = 1.0f, .enter_rating = 1500.0f, .kind = EV_CLAIM }; ev_push(&f[1].ev, &e2);
    return turn.id;
}

/* Witness a declarative / abstained user turn into the session trajectory as
 * the 3-part claim [handle, who, pr] at `ordinal` so subsequent turns recover
 * the user's observation in exact chronological order without fabricating a
 * reply entity. */
static File compose_prompt_file(Ref who, Ref handle, Ref pr, int ordinal){
    const lp_trust_class *uc = lp_trust_class_named("UserPromptContent");
    File f; memset(&f, 0, sizeof f);
    Ref p1[3] = { handle, who, pr };
    p1[0].said = LP_SAID_TUPLE; p1[1].said = 0; p1[2].said = 0;
    Ref c1 = said_claim(compose(p1, 3, ref_above(p1, 3)));
    c1.outcome = (uint8_t)lp_outcome_of(1.0, &c1.spare);
    c1.position = (uint32_t)ordinal;
    Ref u_tr[2] = { said_metadata(who), c1 };
    Ref u_trunk = compose(u_tr, 2, ref_above(u_tr, 2));
    f.path = "the prompt"; f.witness = who; f.lineage = who; f.has_lineage = 1;
    f.trust = uc ? uc->prior : 0.3; f.trunk = u_trunk; f.file = u_trunk; f.has_file = 1;
    Event e1 = { .claim = c1.id, .witnessed = c1.id, .score = 1.0f, .enter_rating = 1500.0f,
                 .position = (uint32_t)ordinal, .kind = EV_CLAIM };
    ev_push(&f.ev, &e1);
    return f;
}

/* Witness a turn's decision identity, active firmware hash, disposition,
 * supporting derivation claims ("derived from"), and any OODA-rejected
 * candidates permanently into the 4-table substrate under InternalMonologue
 * trust (0.10), scoped to responder lineage so `laplace forget` cleanly rolls
 * back every entity and attestation with zero residual rows. */
static File compose_decision_file(Ref by, Ref handle, Ref pr, int has_resp, Ref resp,
                                  const lp_id *decision_id, const lp_id *fw_image_id, const char *disposition,
                                  const lp_id *claims, size_t nclaims,
                                  const State *st,
                                  int ordinal){
    const lp_trust_class *mc = lp_trust_class_named("InternalMonologue");
    double trust = mc ? mc->prior : 0.10;

    Ref turn_ref = pr;
    if (has_resp) {
        Ref tp[2] = { pr, resp }; tp[0].said = tp[1].said = 0;
        turn_ref = compose(tp, 2, ref_above(tp, 2));
    }
    turn_ref.said = turn_ref.outcome = turn_ref.position = turn_ref.spare = 0;

    char dec_hex[33], fw_hex[33];
    lp_id_hex(decision_id, dec_hex);
    lp_id_hex(fw_image_id ? fw_image_id : &(lp_id){{0}}, fw_hex);
    Ref dec_ref = text_ref(CTX[0], (const uint8_t *)dec_hex, 32);
    Ref fw_ref = text_ref(CTX[0], (const uint8_t *)fw_hex, 32);
    Ref disp_ref = text_ref(CTX[0], (const uint8_t *)disposition, strlen(disposition));
    Ref r_dec = text_ref(CTX[0], (const uint8_t *)"decision", 8);
    Ref r_disp = text_ref(CTX[0], (const uint8_t *)"disposition", 11);
    Ref r_fw = text_ref(CTX[0], (const uint8_t *)"firmware", 8);
    Ref r_from = text_ref(CTX[0], (const uint8_t *)"derived from", 12);
    Ref r_rej = text_ref(CTX[0], (const uint8_t *)"rejected", 8);

    File f; memset(&f, 0, sizeof f);
    f.path = "turn-decision"; f.witness = by; f.lineage = by; f.has_lineage = 1;
    f.trust = trust;

    lp_vec(Ref) body_refs = {0};
    /* 1. [turn, "decision", dec_hex], [turn, "disposition", disp], [turn, "firmware", fw_hex] */
    {
        Ref c1p[3] = { turn_ref, r_dec, dec_ref };
        Ref c1 = said_claim(compose(c1p, 3, ref_above(c1p, 3)));
        c1.outcome = (uint8_t)lp_outcome_of(1.0, &c1.spare); c1.position = (uint32_t)ordinal;
        lp_push(&body_refs, c1);
        Event ev = { .claim = c1.id, .witnessed = c1.id, .score = 1.0f, .enter_rating = 1500.0f,
                     .position = (uint32_t)ordinal, .kind = EV_CLAIM };
        ev_push(&f.ev, &ev);
    }
    {
        Ref c2p[3] = { turn_ref, r_disp, disp_ref };
        Ref c2 = said_claim(compose(c2p, 3, ref_above(c2p, 3)));
        c2.outcome = (uint8_t)lp_outcome_of(1.0, &c2.spare); c2.position = (uint32_t)ordinal;
        lp_push(&body_refs, c2);
        Event ev = { .claim = c2.id, .witnessed = c2.id, .score = 1.0f, .enter_rating = 1500.0f,
                     .position = (uint32_t)ordinal, .kind = EV_CLAIM };
        ev_push(&f.ev, &ev);
    }
    {
        Ref c3p[3] = { turn_ref, r_fw, fw_ref };
        Ref c3 = said_claim(compose(c3p, 3, ref_above(c3p, 3)));
        c3.outcome = (uint8_t)lp_outcome_of(1.0, &c3.spare); c3.position = (uint32_t)ordinal;
        lp_push(&body_refs, c3);
        Event ev = { .claim = c3.id, .witnessed = c3.id, .score = 1.0f, .enter_rating = 1500.0f,
                     .position = (uint32_t)ordinal, .kind = EV_CLAIM };
        ev_push(&f.ev, &ev);
    }
    /* 2. [dec_hex, "derived from", claim_hex] for each unique supporting substrate claim */
    lp_idmap *seen = lp_idmap_new();
    for (size_t i = 0; i < nclaims; i++) {
        if (lp_id_eq(&claims[i], &(lp_id){{0}})) continue;
        bool fresh = false;
        lp_idmap_put(seen, &claims[i], &fresh);
        if (!fresh) continue;
        char ch[33]; lp_id_hex(&claims[i], ch);
        Ref cr = text_ref(CTX[0], (const uint8_t *)ch, 32);
        Ref cp[3] = { dec_ref, r_from, cr };
        Ref cl = said_claim(compose(cp, 3, ref_above(cp, 3)));
        cl.outcome = (uint8_t)lp_outcome_of(1.0, &cl.spare); cl.position = (uint32_t)ordinal;
        lp_push(&body_refs, cl);
        Event ev = { .claim = cl.id, .witnessed = cl.id, .score = 1.0f, .enter_rating = 1500.0f,
                     .position = (uint32_t)ordinal, .kind = EV_CLAIM };
        ev_push(&f.ev, &ev);
    }
    lp_idmap_free(seen);

    /* 3. OODA-rejected candidates: [turn, "rejected", rej_hex] + negative [rej_ref, pr] (score 0.0) */
    /* Only publication needs to verify that a rejected spelling reconstructs
     * the exact entity. Prefetch one frontier for the whole decision and
     * validate each distinct stored spelling once, retaining every occurrence. */
    lp_idmap *stored=lp_idmap_sized(sizeof(Ref));
    for (size_t i=0;st->rd && i<st->ooda_rejected.n;i++) {
        const RejectedDecision *r=st->ooda_rejected.v+i;
        if (!r->projected && !lp_id_eq(&r->id,&(lp_id){{0}}))
            lp_idmap_put(stored,&r->id,NULL);
    }
    if (lp_idmap_count(stored)) {
        reader_prefetch(st->rd,lp_idmap_keys(stored),lp_idmap_count(stored),0);
        for (size_t i=0;i<lp_idmap_count(stored);i++) {
            char *text=reader_text(st->rd,lp_idmap_key(stored,i),0);
            if (text && *text) *(Ref *)lp_idmap_at(stored,i)=text_ref(CTX[0],(const uint8_t *)text,strlen(text));
            free(text);
        }
    }
    for (size_t i=0;i<st->ooda_rejected.n;i++) {
        const RejectedDecision *r=st->ooda_rejected.v+i;
        if (lp_id_eq(&r->id,&(lp_id){{0}})) continue;
        char rh[33]; lp_id_hex(&r->id, rh);
        Ref rhr = text_ref(CTX[0], (const uint8_t *)rh, 32);
        Ref rp[3] = { turn_ref, r_rej, rhr };
        Ref rc = said_claim(compose(rp, 3, ref_above(rp, 3)));
        rc.outcome = (uint8_t)lp_outcome_of(1.0, &rc.spare); rc.position = (uint32_t)ordinal;
        lp_push(&body_refs, rc);
        Event ev = { .claim = rc.id, .witnessed = rc.id, .score = 1.0f, .enter_rating = 1500.0f,
                     .position = (uint32_t)ordinal, .kind = EV_CLAIM };
        ev_push(&f.ev, &ev);
        const Ref *stored_ref=r->projected ? NULL : lp_idmap_lookup(stored,&r->id);
        if (stored_ref || (r->prior && *r->prior)) {
            Ref rr=stored_ref ? *stored_ref : text_ref(CTX[0],(const uint8_t *)r->prior,strlen(r->prior));
            if (lp_id_eq(&rr.id,&r->id)) {
                Ref np[2] = { rr, pr }; np[0].said = np[1].said = 0;
                Ref nc = said_claim(compose(np, 2, ref_above(np, 2)));
                nc.outcome = (uint8_t)lp_outcome_of(0.0, &nc.spare); nc.position = (uint32_t)ordinal;
                lp_push(&body_refs, nc);
                Event nev = { .claim = nc.id, .witnessed = nc.id, .score = 0.0f, .enter_rating = 1500.0f,
                              .position = (uint32_t)ordinal, .kind = EV_CLAIM };
                ev_push(&f.ev, &nev);
            }
        }
    }

    lp_idmap_free(stored);
    Ref body = body_refs.n == 1 ? body_refs.v[0]
             : compose(body_refs.v, (uint32_t)body_refs.n, ref_above(body_refs.v, body_refs.n));
    lp_vec_free(&body_refs);
    Ref hclean = handle; hclean.said = LP_SAID_TUPLE;
    Ref tr[3] = { said_metadata(by), hclean, body };
    Ref trunk = compose(tr, 3, ref_above(tr, 3));
    f.trunk = trunk; f.file = trunk; f.has_file = 1;

    return f;
}

/* A decision and its observation share one transaction and one publication
 * frontier. The explicit 'said' command has no generated decision. */
static int publish_turn(PGconn *pg, Ref who, Ref by, Ref handle, Ref pr, const Ref *response,
                        int ordinal, const WitnessState *ws, LoadStats *stats, lp_id *id){
    if (!pg || (ws && !ws->disposition)) return 1;
    File files[3] = {0};
    int n = 0;
    lp_id turn = pr.id;
    if (response) {
        turn = compose_turn_files(files, who, by, handle, pr, *response, ordinal);
        n = 2;
    } else files[n++] = compose_prompt_file(who, handle, pr, ordinal);
    if (ws) {
        const State *st = ws->st;
        Ids claims = {0};
        if (response) {
            for (size_t i = 0; i < st->emitted_claims.n; i++) lp_push(&claims, st->emitted_claims.v[i]);
            for (size_t i = 0; i < st->binding_claims.n; i++) lp_push(&claims, st->binding_claims.v[i]);
        }
        for (size_t i = 0; i < ws->out->operation_claims.n; i++) lp_push(&claims, ws->out->operation_claims.v[i]);
        files[n++] = compose_decision_file(by, handle, pr, response != NULL, response ? *response : (Ref){0},
                                           &ws->decision_id, &st->fw->id.image_id, ws->disposition,
                                           claims.v, claims.n, st, ordinal);
        lp_vec_free(&claims);
    }
    int failed = lp_publish_files(pg, files, n, stats);
    for (int i = 0; i < n; i++) free(files[i].ev.e);
    if (!failed) *id = turn;
    return failed;
}

int lp_program_publish_turn(const WitnessState *ws, LoadStats *stats, lp_id *turn){
    Ref by = text_ref(CTX[0], (const uint8_t *)ws->responder, strlen(ws->responder));
    return publish_turn(ws->st->pg, ws->who, by, ws->handle, ws->pr, ws->outn ? &ws->resp : NULL,
                        ws->ordinal, ws, stats, turn);
}

static void receipt_id(FILE *R, const char *key, const lp_id *id){ char h[33]; lp_id_hex(id, h); fprintf(R, ",\"%s\":\"%s\"", key, h); }
static void receipt_end(FILE *R){ fputs("}\n", R); fflush(R); }

static void receipt_slots(FILE *R, uint64_t mask){
    const lp_highway *hw = lp_highway_map(NULL);
    if (!hw) return;
    int comma = 0;
    fputs(",\"slots\":[", R);
    for (size_t i = 0; i < hw->nbanks; i++) {
        const lp_bank *bank = &hw->bank[i];
        if (!(mask & lp_mask_field(bank))) continue;
        for (uint32_t slot = 0; slot < bank->list->count; slot++) {
            if (!lp_mask_has(mask, bank, slot)) continue;
            if (comma++) fputc(',', R);
            fputs("{\"bank\":", R); lp_fput_json(R, bank->name);
            fprintf(R, ",\"slot\":%u", slot);
            const char *label = lp_highway_identifier(hw, bank->list, slot);
            if (label) { fputs(",\"name\":", R); lp_fput_json(R, label); }
            fputc('}', R);
        }
    }
    fputc(']', R);
}

/* Summarize the actual scoped holder batches before releasing their
 * borrowed paths. Repeated occurrences share one count by identity.
 * Never enumerate keys supplied only by earlier discourse. */
static void receipt_postings(FILE *R,const State *st,const Retrieval *batch){
    typedef struct { int claims,stood,observations; } Counts;
    Counts *counts=lp_zalloc((size_t)batch->nkeys*sizeof *counts);
    for (int i=0;i<batch->nrows;i++){
        const Hold *row=batch->rows+i;
        Counts *c=counts+row->src;
        if (row->claim) { c->claims++; c->stood+=row->stood!=0; }
        else c->observations++;
    }
    fputs(",\"postings\":[",R);
    int comma=0;
    for (int i=0;i<batch->nkeys;i++){
        if (batch->positions[i]==-2) continue;
        const Counts *c=counts+i;
        fprintf(R,"%s{\"claims\":%d,\"standing_claims\":%d,\"observations\":%d,\"claim_saturated\":%s,\"observation_saturated\":%s",
                comma++?",":"",c->claims,c->stood,c->observations,
                batch->hub[2*i]==LP_INPUT_SATURATED?"true":"false",batch->hub[2*i+1]==LP_INPUT_SATURATED?"true":"false");
        if (!lp_input_probed(batch->hub[2*i])) fputs(",\"probed\":false",R);
        if (batch->hub[2*i]==LP_INPUT_CONTEXT) fputs(",\"contextual\":true",R);
        receipt_id(R,"id",lp_idmap_key(batch->keys,(size_t)i));
        fputc('}',R);
    }
    fputs("],\"spans\":[",R);
    static const char *const sources[]={
        [LP_SPAN_WINDOW]="window",[LP_SPAN_ALTERNATIVE]="alternative",
        [LP_SPAN_ANCHOR]="anchor",[LP_SPAN_PARENT]="parent",[LP_SPAN_PACKED]="packed"
    };
    for (size_t j=0;j<st->span_addresses.n;j++) {
        const SpanAddress *a=st->span_addresses.v+j;
        const lp_id *id=&st->spans[a->slot].id;
        int64_t k=lp_idmap_find(batch->keys,id);
        bool contextual=k>=0 && batch->hub[2*k]==LP_INPUT_CONTEXT;
        bool probed=k>=0 && lp_input_probed(batch->hub[2*k]);
        Counts c=probed ? counts[k] : (Counts){0};
        fprintf(R,"%s{\"begin\":%d,\"end\":%d,\"sentence\":%u,\"source\":\"%s\","
                "\"probed\":%s,\"contextual\":%s,\"claims\":%d,\"standing_claims\":%d,\"observations\":%d,"
                "\"claim_saturated\":%s,\"observation_saturated\":%s",
                j?",":"",a->begin,a->end,st->sentence[a->begin],sources[a->source],
                probed?"true":"false",contextual?"true":"false",c.claims,c.stood,c.observations,
                probed && batch->hub[2*k]==LP_INPUT_SATURATED?"true":"false",
                probed && batch->hub[2*k+1]==LP_INPUT_SATURATED?"true":"false");
        receipt_id(R,"id",id);
        fputc('}',R);
    }
    fputc(']',R);
    lp_free(counts);
}

void lp_program_receipt_resolve(FILE *R, const lp_id *firmware_id, const lp_id *program_id, const lp_id *prompt, const lp_id *response, const char *user, const char *session, int ordinal, int nturn, const State *st,const Retrieval *batch){
    if (!R) return;
    fputs("{\"event\":\"resolve\"", R);
    if (firmware_id) receipt_id(R, "firmware_id", firmware_id);
    if (program_id) receipt_id(R, "program_id", program_id);
    receipt_id(R, "prompt", prompt); if (response) receipt_id(R, "response", response);
    fputs(",\"user\":", R); lp_fput_json(R, user); fputs(",\"session\":", R); lp_fput_json(R, session);
    fprintf(R, ",\"ordinal\":%d,\"turns_before\":%d", ordinal, nturn);
    if (st) {
        fprintf(R, ",\"discourse_count\":%zu,\"stored_messages\":%zu", st->disc.n,st->stored_count);
        if (st->witness_scoped) fprintf(R, ",\"scope_count\":%d", st->nwitness_scope);
        fputs(",\"elect\":[", R);
        for (int i = 0; i < st->fw->nelect; i++) {
            if (i) fputc(',', R);
            lp_fput_json(R, lp_election_key[st->fw->elect[i]]);
        }
        fputc(']', R);
        fprintf(R, ",\"prompt_tier\":%u,\"scoped\":%s,\"fan\":%d,\"hops\":%d,\"roles\":[",
                st->prompt_tier, st->witness_scoped ? "true" : "false", st->fw->fan, st->fw->hops);
        for (int i = 0; i < st->nocc; i++) {
            int64_t k=batch ? lp_idmap_find(batch->keys,&st->occ[i]) : -1;
            if (i) fputc(',', R);
            fprintf(R, "{\"index\":%d,\"offset\":%zu,\"length\":%zu,\"sentence\":%u", i, st->occ_off[i], st->occ_len[i], st->sentence[i]);
            receipt_id(R, "id", &st->occ[i]);
            fprintf(R, ",\"tier\":%u,\"exact_probed\":%s,\"salience\":%.17g,\"info_bits\":%.17g",
                    st->occ_tier[i], k>=0 && lp_input_probed(batch->hub[2*k]) ? "true" : "false", st->salience[i], st->info_bits[i]);
            if (i < st->nsalience && st->salience_rows) {
                const LpSalienceRow *row = &st->salience_rows[i];
                fprintf(R, ",\"span_lift\":%.17g", row->span_lift);
                if (st->unary_normalization) fputs(",\"loss_contrast\":null,\"normalization\":\"unary\"",R);
                else fprintf(R,",\"loss_contrast\":%.17g",row->loss_contrast);
            }
            if (k>=0) {
                fprintf(R, ",\"claim_saturated\":%s", batch->hub[2*k]==LP_INPUT_SATURATED ? "true" : "false");
                if (batch->hub[2*k]==LP_INPUT_CONTEXT) fputs(",\"contextual\":true",R);
            }
            if (st->df_ready) fprintf(R, ",\"exact_df\":%" PRId64, st->df_exact[i]);
            if (st->has_occ_lower[i]) {
                receipt_id(R, "alternative_id", &st->occ_lower[i]);
                fprintf(R, ",\"alternative_df\":%" PRId64, st->df[i]);
            }
            if (st->has_occ_mask[i]) {
                fprintf(R, ",\"mask\":\"%016llx\"", (unsigned long long)st->occ_mask[i]);
                receipt_slots(R, st->occ_mask[i]);
            }
            if (!lp_id_eq(&st->role_read[i], &(lp_id){{0}})) receipt_id(R, "role_id", &st->role_read[i]);
            fprintf(R, ",\"role_lower\":%.17g", st->role_lower[i]);
            if (!lp_id_eq(&st->role_claim[i], &(lp_id){{0}})) {
                receipt_id(R, "role_claim", &st->role_claim[i]);
                if (st->role_arc && !lp_id_eq(st->role_arc+i,&(lp_id){{0}}))
                    receipt_id(R, "role_arc", st->role_arc+i);
                fprintf(R, ",\"role_confidence\":%.17g", st->role_confidence[i]);
            } else if (st->role_confidence[i] > 0.0)
                fprintf(R,",\"role_tied\":true,\"possible_weight\":%.17g",st->possible_weight[i]);
            fprintf(R, ",\"weight\":%.17g}", st->role[i]);
        }
        fputs("],\"parents\":[",R);
        for (size_t j=0;j<st->parents.n;j++) {
            const PromptParent *p=st->parents.v+j;
            int64_t k=batch ? lp_idmap_find(batch->keys,&p->id) : -1;
            fprintf(R,"%s{\"begin\":%d,\"end\":%d,\"tier\":%u,\"exact_probed\":%s",
                    j?",":"",p->begin,p->end,p->tier,k>=0 && lp_input_probed(batch->hub[2*k]) ? "true" : "false");
            receipt_id(R,"id",&p->id);
            fputc('}',R);
        }
        fputc(']',R);
        if (batch) receipt_postings(R,st,batch);
    }
    receipt_end(R);
}

static int receipt_bit(const Bits *b, int i){
    return (int)bit_test(b, i);
}

static void receipt_positions(FILE *r, const char *name, const Bits *bits, int count){
    fprintf(r,",\"%s\":[",name);
    int comma=0;
    for (int i=0;i<count;i++) if (receipt_bit(bits,i)) fprintf(r,"%s%d",comma++?",":"",i);
    fputc(']',r);
}

/* Occurrence indices preserve repeated uses of one ID. No text lookup or extra probe. */
/* One bounded snapshot before proposal. Use the real field and the same
 * eligibility rule as SELECT. No new retrieval during inspection. */
/* Observe the existing pass without adding an ID to a query, a field, a
 * candidate set or a witness. The caller selects IDs before the turn. */
void lp_program_receipt_watch(const LpForwardRequest *req, const State *st, const Field *fd,
                              const char *stage, int round, const Hold *rows, int nr,
                              const Prop *proposals, int np){
    FILE *R = req->receipt_out;
    if (!R || !req->read_only || !req->nwatch) return;
    double mean = lp_mean_composed_role(st);
    Bits anchors = {0};
    for (int i = 0; i < st->nocc; i++)
        if (receipt_bit(&st->open,i) && st->polarity[i] >= 0 && lp_is_anchor_occ(st,i,mean))
            bit_set(st->pool, &anchors,i);
    fprintf(R,"{\"event\":\"watch\",\"stage\":\"%s\",\"round\":%d,\"languages\":%d,"
              "\"probes\":%llu,\"anchors\":[",stage,round,st->nlang,(unsigned long long)st->work.db_probes);
    int comma = 0;
    for (int i = 0; i < st->nocc; i++) if (receipt_bit(&anchors,i)) fprintf(R,"%s%d",comma++ ? "," : "",i);
    fputs("],\"entries\":[",R);
    for (int i = 0; i < req->nwatch; i++) {
        const lp_id *id = &req->watch_ids[i];
        const Cell *x = fd->m ? cell_find(fd,id) : NULL;
        fprintf(R,"%s{\"present\":%s",i ? "," : "",x ? "true" : "false");
        receipt_id(R,"id",id);
        if (rows) {
            int hits = 0, stood = 0;
            for (int r = 0; r < nr; r++) if (lp_id_eq(id,&rows[r].entity)) {
                hits++; stood += rows[r].claim && rows[r].stood;
            }
            fprintf(R,",\"hits\":%d,\"stood\":%d",hits,stood);
        }
        if (proposals) {
            int proposed = 0;
            for (int p = 0; p < np; p++) if (lp_id_eq(id,&proposals[p].id)) { proposed = 1; break; }
            fprintf(R,",\"in_proposals\":%s",proposed ? "true" : "false");
        }
        if (x) {
            fprintf(R,",\"layer\":%d,\"lateral\":%d,\"bridge\":%d,\"direct\":%d,"
                       "\"supported\":%d,\"joint_evidence\":%d,\"lexical\":%d",
                    x->layer,x->lateral_hop,x->bridge,bit_count_and(&x->direct_support,&anchors),
                    bit_count_and(&x->support,&anchors),bit_count_and(&x->evidence_support,&anchors),
                    bit_count_and(&x->lexical_support,&anchors));
            if (!lp_id_eq(&x->claim_id,&(lp_id){{0}})) receipt_id(R,"navigation_claim",&x->claim_id);
            receipt_positions(R,"evidence_positions",&x->evidence_support,st->nocc);
            receipt_positions(R,"label_positions",&x->label_support,st->nocc);
            if (!lp_id_eq(&x->label_claim,&(lp_id){{0}})) receipt_id(R,"label_claim",&x->label_claim);
            if (!lp_id_eq(&x->binding_claim,&(lp_id){{0}})) receipt_id(R,"binding_claim",&x->binding_claim);
            fprintf(R,",\"label_origin\":%d,\"label_indirect\":%d,\"predicate\":%d",
                    x->label_origin,x->label_indirect,x->evidence_predicate);
            fprintf(R,",\"path_confidence\":%.17g",x->evidence_conf);
            if (!lp_id_eq(&x->evidence,&(lp_id){{0}})) receipt_id(R,lp_ordered_evidence(x, x->evidence) ? "trajectory_first" : "claim_id",&x->evidence);
        }
        fputc('}',R);
    }
    fputc(']',R);
    receipt_end(R);
}

void lp_program_receipt_frontier(FILE *R, const State *st, const Field *fd, const lp_highway *hw, const Bind *bind){
    if (!R) return;
    fputs("{\"event\":\"frontier\"", R);
    receipt_id(R, "program_id", &st->program_id);
    fprintf(R, ",\"scan_depth_stops\":%" PRIu64, st->scan_depth_stops);
    fprintf(R, ",\"cells\":%d,\"probes\":%llu,\"rows\":%llu,\"hops\":%u,\"occurrences\":[",
            fd->n, (unsigned long long)st->work.db_probes, (unsigned long long)st->work.rows_scanned, st->work.hops);
    int comma = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i]) continue;
        const Cell *x = fd->m ? cell_find(fd, &st->occ[i]) : NULL;
        const char *reason = lp_program_answer_exclusion(st, hw, x);
        if (comma++) fputc(',', R);
        fprintf(R, "{\"index\":%d,\"open\":%d,\"present\":%s", i, receipt_bit(&st->open,i), x ? "true" : "false");
        receipt_id(R, "id", &st->occ[i]);
        fprintf(R,",\"readings\":%d",bind[i].ncand);
        if (bind[i].choice >= 0 && bind[i].choice < fd->n && fd->c) {
            receipt_id(R,"reading",&fd->c[bind[i].choice].id);
            int list; uint32_t slot;
            if (hw && lp_concept_reading(hw, &fd->c[bind[i].choice].id, &list, &slot)) {
                fputs(",\"reading_list\":", R);
                lp_fput_json(R, hw->list[list].name);
                fprintf(R, ",\"reading_slot\":%u", slot);
            }
            fprintf(R,",\"ambiguous\":%s",bind[i].level?"true":"false");
        }
        if (st->ctx_hub && st->ctx_hub[i]==LP_INPUT_SATURATED && !st->oov_occ[i]) fputs(",\"observation_saturated\":true",R);
        if (st->ctx_hub && st->ctx_hub[i]==LP_INPUT_CONTEXT) fputs(",\"contextual\":true",R);
        if (reason) { fputs(",\"exclusion\":", R); lp_fput_json(R, reason); }
        if (x) {
            fprintf(R, ",\"open_support\":%d,\"direct_support\":%d",
                    bit_count_and(&x->support, &st->open), bit_count_and(&x->direct_support, &st->open));
            if (!lp_id_eq(&x->claim_id, &(lp_id){{0}})) receipt_id(R, "navigation_claim", &x->claim_id);
            if (!lp_id_eq(&x->evidence, &(lp_id){{0}})) receipt_id(R, lp_ordered_evidence(x, x->evidence) ? "trajectory_first" : "claim_id", &x->evidence);
        }
        fputc('}', R);
    }
    fputc(']', R);
    receipt_end(R);
}

void lp_program_receipt_obligations(FILE *R, int step, const State *st, const Bits *before,
                                    const Bits *anchors, const Bits *focus, const Cell *x,
                                    const Prop *sel, int coordinated, int curated, double rem, double owed0){
    fprintf(R, "{\"event\":\"obligations\",\"step\":%d,\"single_clause\":%d,"
               "\"curated\":%d,\"remaining\":%d,\"initial\":%d,"
               "\"remaining_mass\":%.17g,\"initial_mass\":%.17g,\"enough\":%.17g,\"occurrences\":[",
            step, coordinated, curated, (int)(rem*1000+0.5), (int)(owed0*1000+0.5),
            rem, owed0, st->fw->enough);
    int comma = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (!receipt_bit(before, i)) continue;
        if (comma++) fputc(',', R);
        fprintf(R, "{\"index\":%d,\"offset\":%zu,\"length\":%zu,\"sentence\":%u", i, st->occ_off[i], st->occ_len[i], st->sentence[i]);
        receipt_id(R, "id", &st->occ[i]);
        fprintf(R, ",\"anchor\":%d,\"focus\":%d,\"support\":%d,\"direct\":%d,"
                   "\"strand\":%d,\"walk\":%d,\"beside\":%d,\"ordered\":%d,\"open\":%d}",
                receipt_bit(anchors,i), receipt_bit(focus,i), x && receipt_bit(&x->support,i),
                x && receipt_bit(&x->direct_support,i), receipt_bit(&sel->by[CH_STRAND],i),
                receipt_bit(&sel->by[CH_WALK],i), receipt_bit(&sel->by[CH_BESIDE],i),
                lp_verified_follow(sel) && i>=st->ntraj-1-sel->cont,
                receipt_bit(&st->open,i));
    }
    fputc(']',R);
    receipt_end(R);
}

/* Emit just the ancestry of the elected reading, in dependency order.
 * The dense indices in the receipt are independent of other candidates. */
static void receipt_taxonomy(FILE *R, const State *st, size_t root){
    size_t *index=lp_zalloc((root+1)*sizeof *index);
    index[root]=1;
    for (size_t i=root;i>0;i--) if (index[i]) {
        const TaxonProof *p=&st->taxon.v[i-1];
        if (p->prior) index[p->prior]=1;
        if (p->source) index[p->source]=1;
    }
    fputs(",\"taxonomy\":[",R);
    size_t n=0;
    for (size_t i=1;i<=root;i++) if (index[i]) {
        const TaxonProof *p=&st->taxon.v[i-1];
        if (n) fputc(',',R);
        index[i]=++n;
        fprintf(R,"{\"prior\":%zu,\"source\":%zu,\"direction\":%d",index[p->prior],index[p->source],p->direction);
        if (!lp_id_eq(&p->claim,&(lp_id){{0}})) receipt_id(R,"claim",&p->claim);
        if (!lp_id_eq(&p->sense,&(lp_id){{0}})) receipt_id(R,"sense",&p->sense);
        fputc('}',R);
    }
    fputc(']',R);
    lp_free(index);
}

void lp_program_receipt_step(FILE *R, const State *st, int step, const char *kind, const Prop *sel, const lp_id *claim, const lp_id *attribution, const Cell *cell, const char *text){
    if (!R) return;
    fprintf(R, "{\"event\":\"step\",\"step\":%d,\"kind\":", step); lp_fput_json(R, kind); receipt_id(R, "id", &sel->id);
    if (lp_verified_follow(sel)){
        receipt_id(R,"ordered_path",&sel->ordered_path);
        fprintf(R,",\"ordered_matches\":%" PRId64,sel->times);
    }
    if (claim) receipt_id(R, "claim_id", claim); else fputs(",\"claim_id\":null", R);
    const lp_id *navigation = cell && !lp_id_eq(&cell->claim_id, &(lp_id){{0}}) ? &cell->claim_id : NULL;
    if (navigation) receipt_id(R, "navigation_claim", navigation);
    if (claim) receipt_id(R, "attribution_input", attribution);
    else fputs(",\"attribution_input\":null", R);
    if (claim && cell && lp_id_eq(claim, &cell->evidence) &&
        !lp_id_eq(&cell->binding_claim, &(lp_id){{0}}))
        receipt_id(R, "binding_claim", &cell->binding_claim);
    if (claim && cell && lp_id_eq(claim,&cell->evidence) && cell->catalog_proof) {
        if (sel->bindings) {
            fprintf(R,",\"additional_predicates\":%zu,\"binding_proofs\":[",sel->bindings);
            for (size_t k=sel->binding_proof;k;k=st->catalog.v[k-1].previous) {
                char hex[33]; id_text(&st->catalog.v[k-1].claim,hex);
                fprintf(R,"%s\"%s\"",k==sel->binding_proof ? "" : ",",hex);
            }
            fputc(']',R);
        }
        fputs(",\"catalog_claims\":[",R);
        int comma=0;
        for (size_t k=cell->catalog_proof;k;k=st->catalog.v[k-1].previous) {
            char hex[33]; id_text(&st->catalog.v[k-1].claim,hex);
            fprintf(R,"%s\"%s\"",comma++?",":"",hex);
        }
        fputc(']',R);
    }
    if (claim && cell && lp_id_eq(claim, &cell->evidence) &&
        !lp_id_eq(&cell->lexical_source, &(lp_id){{0}})) {
        receipt_id(R, "lexical_concept", &cell->lexical_concept);
        const ActivityProof *a=cell->activity_evidence;
        if (a) {
            fprintf(R,",\"inference\":{\"kind\":\"class_activity\",\"subject\":%d,\"predicate\":%d,\"object\":%d",
                    a->subject,a->predicate,a->object);
            if (a->classifier>=0) {
                fprintf(R,",\"classifier\":%d,\"marker\":%d",a->classifier,a->marker);
                receipt_id(R,"classifier_entry",&a->classifier_entry);
                receipt_id(R,"classifier_sense",&a->classifier_sense);
                receipt_id(R,"classifier_concept",&a->classifier_concept);
                receipt_id(R,"marker_role",&a->marker_role);
            }
            receipt_id(R, "definition", &a->definition);
            receipt_id(R, "description", &a->description);
            receipt_id(R, "activity", &a->activity);
            receipt_id(R, "phrase", &a->phrase);
            if (!lp_id_eq(&a->subject_form, &(lp_id){{0}})) receipt_id(R, "subject_form", &a->subject_form);
            if (!lp_id_eq(&a->object_form, &(lp_id){{0}})) receipt_id(R, "object_form", &a->object_form);
            if (!lp_id_eq(&a->predicate_form, &(lp_id){{0}})) receipt_id(R, "predicate_form", &a->predicate_form);
            if (!lp_id_eq(&a->example_form, &(lp_id){{0}})) receipt_id(R, "example_form", &a->example_form);
            receipt_id(R, "subject_entry", &a->subject_entry);
            receipt_id(R, "subject_sense", &a->subject_sense);
            receipt_id(R, "subtype", &a->subtype);
            receipt_id(R, "object_entry", &a->object_entry);
            receipt_id(R, "object_sense", &a->object_sense);
            receipt_id(R, "generalization", &a->generalization);
            receipt_id(R, "category_entry", &a->category_entry);
            receipt_id(R, "category_sense", &a->category_sense);
            receipt_id(R, "membership", &a->membership);
            receipt_id(R, "example_membership", &a->example_membership);
            fputc('}',R);
        } else {
            receipt_id(R, "lexical_source_claim", &cell->lexical_source);
            if (cell->taxon_evidence) receipt_taxonomy(R,st,cell->taxon_evidence);
            else receipt_id(R, "lexical_source_sense", &cell->lexical_from);
            fprintf(R,",\"lexical_source_uses\":%" PRId64 ",\"meeting_df\":%" PRId64,sel->source_uses,sel->meeting_df);
            if (!lp_id_eq(&cell->reading_claim,&(lp_id){{0}})) {
                receipt_id(R, "reading_claim", &cell->reading_claim);
                receipt_id(R, "reading_concept", &cell->reading_concept);
            }
        }
        if (!lp_id_eq(&cell->lexical_to, &(lp_id){{0}}))
            receipt_id(R, "lexical_target_sense", &cell->lexical_to);
        else fputs(",\"lexical_definition\":true", R);
    }
    if (cell && cell->traj_votes >= 2) {
        fprintf(R, ",\"trajectory_votes\":%d", cell->traj_votes);
        receipt_id(R, "trajectory_first", &cell->trajectory[0]);
        receipt_id(R, "trajectory_second", &cell->trajectory[1]);
    }
    fputs(",\"text\":", R); lp_fput_json(R, text);
    fprintf(R, ",\"grounds\":%.6g,\"continuity\":%d,\"confidence\":%.6g", sel->grounds/1000.0, sel->cont, sel->conf); receipt_end(R);
}

void lp_program_receipt_realize(FILE *R, const lp_id *firmware_id, const lp_id *program_id, const lp_id *decision_id, const char *text, const char *disposition){
    if (!R) return;
    fputs("{\"event\":\"realize\",\"text\":", R); lp_fput_json(R, text); fputs(",\"disposition\":", R); lp_fput_json(R, disposition);
    if (firmware_id) receipt_id(R, "firmware_id", firmware_id);
    if (program_id) receipt_id(R, "program_id", program_id);
    if (decision_id) receipt_id(R, "decision_id", decision_id);
    receipt_end(R);
}

void lp_program_receipt_witnessed(FILE *R, const lp_id *turn, const lp_id *response, int ordinal, unsigned long long entities){
    if (!R) return;
    fputs("{\"event\":\"witness\",\"witnessed\":true", R); receipt_id(R, "turn", turn);
    if (response) receipt_id(R, "response", response); else fputs(",\"response\":null", R);
    fprintf(R, ",\"ordinal\":%d,\"entities\":%llu", ordinal, entities); receipt_end(R);
}

void lp_program_receipt_unwitnessed(FILE *R, const lp_id *turn, int held, const char *reason){
    if (!R) return;
    fputs("{\"event\":\"witness\",\"witnessed\":false", R);
    if (held) fprintf(R, ",\"held\":%d", held > 0 ? held : 0); else fputs(",\"held\":null", R);
    if (turn) receipt_id(R, "turn", turn); else fputs(",\"turn\":null", R);
    fputs(",\"reason\":", R); lp_fput_json(R, reason); receipt_end(R);
}

lp_id lp_program_compute_program_id(lp_text *c, const lp_id *prompt, const lp_id *firmware_id, const lp_id *handle, int ordinal){
    char ord[16]; int ol = snprintf(ord, sizeof ord, "%d", ordinal);
    lp_id ord_id = lp_text_decompose(c, (const uint8_t *)ord, (size_t)ol, NULL, NULL).id;
    const lp_id parts[4] = { *prompt, *firmware_id, *handle, ord_id };
    lp_id out; lp_id_compose(parts, 4, &out); return out;
}

static uint8_t *said_text(const char *arg, int files, const char *what, size_t *n){
    uint8_t *text;
    if (!files) { *n = strlen(arg); text = malloc(*n + 1); if (text) memcpy(text, arg, *n + 1); }
    else {
        FILE *f = fopen(arg, "rb"); if (!f) { fprintf(stderr, "said: the %s's file %s: %s\n", what, arg, strerror(errno)); return NULL; }
        size_t cap = 1 << 16; text = malloc(cap); *n = 0; size_t k;
        while (text && (k = fread(text + *n, 1, cap - *n, f)) > 0) { *n += k; if (*n == cap) { cap *= 2; text = xrealloc(text, cap); } }
        fclose(f);
    }
    if (!text) { perror("said"); return NULL; }
    if (!*n) { fprintf(stderr, "said: the %s is empty: no turn\n", what); free(text); return NULL; }
    for (size_t i = 0; i < *n; ) { uint32_t cp; if (!text[i] || !lp_utf8_next(text, *n, &i, &cp)) { fprintf(stderr, "said: the %s is not UTF-8 text\n", what); free(text); return NULL; } }
    return text;
}

static const char *default_turn_user(void){
    const os_config_t *c = os_config();
    if (c->db_role[0]) return c->db_role;
    const char *u = getenv("USER");
    if (u && *u) return u;
    u = getenv("USERNAME");
    return (u && *u) ? u : "user";
}

int cmd_said(int argc, char **argv){
    const char *conninfo = laplace_db(), *fwp = NULL, *user = default_turn_user(), *session = NULL, *by = "Laplace", *receipt = NULL; int files = 0;
    int a = opts(argc, argv, (const Opt[]){ { .flag = "-d", .kind = 's', .at = &conninfo }, { .flag = "--firmware", .kind = 's', .at = &fwp }, { .flag = "--as", .kind = 's', .at = &user }, { .flag = "--session", .kind = 's', .at = &session },
                                            { .flag = "--by", .kind = 's', .at = &by }, { .flag = "--files", .kind = 'b', .at = &files }, { .flag = "--receipt", .kind = 's', .at = &receipt }, { 0 } });
    if (a + 2 != argc) { fprintf(stderr, "usage: laplace said [-d conninfo] [--firmware FILE] [--as USER] [--session NAME] [--by NAME] [--files] [--receipt FILE] prompt response\n"); return 2; }
    if (!user || !*user) user = "user"; if (!session) session = "session";
    if (!*session || !*by) { fprintf(stderr, "said: a session and a responder have names\n"); return 2; }
    FILE *rcp = receipt ? fopen(receipt, "wb") : NULL;
    if (receipt && !rcp) { fprintf(stderr, "the receipt %s: %s\n", receipt, strerror(errno)); return 1; }
    double T = now();
    size_t np, nr; uint8_t *prompt = said_text(argv[a], files, "prompt", &np); if (!prompt) { if (rcp) fclose(rcp); return 1; }
    uint8_t *response = said_text(argv[a + 1], files, "response", &nr); if (!response) { free(prompt); if (rcp) fclose(rcp); return 1; }
    Firmware fw = firmware_for(fwp, FW_PULL);
    tier0_open(NULL); firmware_ids(&fw); table_init(); ctx_open(1);
    Ref pr = text_ref(CTX[0], prompt, np), resp = text_ref(CTX[0], response, nr);
    Ref who, handle = lp_program_session_handle(user, session, &who), speaker = text_ref(CTX[0], (const uint8_t *)by, strlen(by));
    Ref tp[2] = { pr, resp }; tp[0].said = tp[1].said = 0; Ref turn = compose(tp, 2, ref_above(tp, 2));
    PGconn *pg = db_read(conninfo); int nturn, ordinal, held = 0;
    Claim *tc = lp_program_session_turns(pg, &fw, &handle.id, &nturn, &ordinal);
    for (int i = 0; i < nturn && !held; i++) if (lp_id_eq(&tc[i].part[1], &turn.id)) held = tc[i].position ? tc[i].position : -1;
    free(tc);
    lp_id program_id = lp_program_compute_program_id(CTX[0], &pr.id, &fw.id.image_id, &handle.id, held > 0 ? held : held ? 0 : ordinal);
    char ti[33], pi[33], ri[33]; lp_id_hex(&turn.id, ti); lp_id_hex(&pr.id, pi); lp_id_hex(&resp.id, ri);
    printf("RESOLVE    prompt %s, tier %d; response %s, tier %d; session \"%s\" of %s, %d turn%s before it\n", pi, pr.tier, ri, resp.tier, session, user, nturn, nturn == 1 ? "" : "s");
    lp_program_receipt_resolve(rcp, &fw.id.image_id, &program_id, &pr.id, &resp.id, user, session, held > 0 ? held : held ? 0 : ordinal, nturn, NULL,NULL);
    if (held) {
        if (held > 0) printf("WITNESS    turn %s is held by the session, at %d: nothing is witnessed again\n", ti, held);
        else printf("WITNESS    turn %s is held by the session: nothing is witnessed again\n", ti);
        lp_program_receipt_unwitnessed(rcp, &turn.id, held, "the turn is held by the session: nothing is witnessed again");
    } else {
        LoadStats ls = { 0 }; lp_id id;
        if (publish_turn(pg, who, speaker, handle, pr, &resp, ordinal, NULL, &ls, &id)) { PQfinish(pg); if (rcp) fclose(rcp); free(prompt); free(response); return 1; }
        printf("WITNESS    turn %s, at %d in the session: %llu entities new, the user's [session, turn] and %s's [response, prompt]\n", ti, ordinal, (unsigned long long)ls.ent_rows, by);
        lp_program_receipt_witnessed(rcp, &id, &resp.id, ordinal, (unsigned long long)ls.ent_rows);
    }
    printf("\ntotal %.1f ms\n", (now() - T) * 1000);
    PQfinish(pg);
    if (rcp) fclose(rcp); free(prompt); free(response); return 0;
}

/* Parse read-only witness scopes and diagnostic selections. An invalid
 * selector must never fall back to an unrestricted request. */
lp_id *lp_parse_id_selection(const char *text, int *count){
    size_t len = strlen(text);
    if (len % 33 != 32 || len / 33 >= INT_MAX) return NULL;
    size_t n = len / 33 + 1;
    lp_id *ids = malloc(n * sizeof *ids);
    if (!ids) return NULL;
    for (size_t i = 0; i < n; ++i) {
        char hex[33];
        memcpy(hex, text + i*33, 32);
        hex[32] = 0;
        if ((i && text[i*33-1] != ',') || !lp_id_unhex(hex, &ids[i])) {
            free(ids);
            return NULL;
        }
    }
    lp_sort(ids, n, sizeof *ids, lp_id_cmp);
    for (size_t i = 1; i < n; ++i)
        if (lp_id_eq(&ids[i-1], &ids[i])) { free(ids); return NULL; }
    *count = (int)n;
    return ids;
}

int lp_forward_write_work(FILE *out,const LpForwardResult *res){
    const lp_work_counters *w = &res->work;
    /* Keep the reproducible file receipt independent of elapsed time. */
    fprintf(out,"{\"event\":\"work\",\"wall_us\":%llu,\"db_probes\":%llu,\"rows_scanned\":%llu,"
           "\"pg_scan_status\":\"%s\",",
           (unsigned long long)w->wall_us, (unsigned long long)w->db_probes,
           (unsigned long long)w->rows_scanned, res->pg_scan_status ? res->pg_scan_status : "not_collected");
    if (res->pg_scan_status && !strcmp(res->pg_scan_status,"measured")) {
        fprintf(out,"\"pg_gin_scans\":%llu,\"pg_postings\":%llu,\"pg_heap_visited\":%llu,"
               "\"pg_exact_pages\":%llu,\"pg_lossy_pages\":%llu,",
               (unsigned long long)res->pg_gin_scans, (unsigned long long)res->pg_postings_nominated,
               (unsigned long long)res->pg_heap_visited, (unsigned long long)res->pg_exact_pages,
               (unsigned long long)res->pg_lossy_pages);
    } else {
        fputs("\"pg_gin_scans\":null,\"pg_postings\":null,\"pg_heap_visited\":null,"
              "\"pg_exact_pages\":null,\"pg_lossy_pages\":null,",out);
    }
    fprintf(out,"\"bytes_alloc\":%llu,\"hops\":%u,\"tokens_out\":%u,\"truncated\":%s,\"exhausted_reason\":%d}\n",
           (unsigned long long)w->bytes_alloc,
           w->hops, w->tokens_out, w->truncated ? "true" : "false", w->exhausted_reason);
    return fflush(out) || ferror(out);
}

int cmd_turn(int argc, char **argv){
    const char *preset = NULL;
    const char *witness_ids = NULL, *watch_ids = NULL;
    const char *conninfo = laplace_db(), *fwp = NULL, *user = default_turn_user(), *session = NULL, *receipt = NULL;
    const char *code_file = NULL, *code_lang = "c", *verify_cmd = NULL;
    int read_only = 0, files = 0, write_back = 0, stream_receipt = 0, show_times = 0, want_unbounded = 0; long long seedv = -1;
    int a = opts(argc, argv, (const Opt[]){
        { .flag = "-d", .kind = 's', .at = &conninfo },
        { .flag = "--firmware", .kind = 's', .at = &fwp },
        { .flag = "--as", .kind = 's', .at = &user },
        { .flag = "--session", .kind = 's', .at = &session },
        { .flag = "--seed", .kind = 'l', .at = &seedv },
        { .flag = "--read", .kind = 'b', .at = &read_only },
        { .flag = "--times", .kind = 'b', .at = &show_times },
        { .flag = "--unbounded", .kind = 'b', .at = &want_unbounded },
        { .flag = "--envelope", .kind = 's', .at = &preset },
        { .flag = "--watch-ids", .kind = 's', .at = &watch_ids },
        { .flag = "--witness-ids", .kind = 's', .at = &witness_ids },
        { .flag = "--files", .kind = 'b', .at = &files },
        { .flag = "--receipt", .kind = 's', .at = &receipt },
        { .flag = "--receipt-stdout", .kind = 'b', .at = &stream_receipt },
        { .flag = "--code-file", .kind = 's', .at = &code_file },
        { .flag = "--lang", .kind = 's', .at = &code_lang },
        { .flag = "--verify-cmd", .kind = 's', .at = &verify_cmd },
        { .flag = "--write", .kind = 'b', .at = &write_back },
        { 0 }
    });
    /* opts stops on unknown flags and on options missing their value.
     * Neither may enter the session as testimony. Escape literal prompts with --. */
    if (a < argc && !strcmp(argv[a], "--")) a++;
    else if (a < argc && (!strncmp(argv[a], "--", 2) || !strcmp(argv[a], "-d"))) {
        fprintf(stderr, "turn: unknown or incomplete option %s\n", argv[a]);
        return 2;
    }
    if (a + 1 != argc || (stream_receipt && receipt)) {
        fprintf(stderr, "usage: laplace turn [-d conninfo] [--firmware FILE] [--as USER] [--session NAME] [--seed N] [--envelope fast|standard|deep|unlimited | --unbounded] [--read [--witness-ids ID,ID,...] [--watch-ids ID,ID,...]] [--files] [--receipt FILE | --receipt-stdout] [--code-file FILE] [--lang LANG] [--verify-cmd CMD] [--write] [--] prompt\n");
        return 2;
    }
    lp_envelope cli_env = want_unbounded || os_config()->unbounded
        ? lp_envelope_preset(LP_ENVELOPE_UNLIMITED) : lp_default_turn_envelope();
    if (preset) {
        if (want_unbounded) {
            fputs("turn: choose either --envelope or --unbounded\n", stderr);
            return 2;
        }
        if (!strcmp(preset,"fast")) cli_env = lp_envelope_preset(LP_ENVELOPE_FAST);
        else if (!strcmp(preset,"standard")) cli_env = lp_envelope_preset(LP_ENVELOPE_STANDARD);
        else if (!strcmp(preset,"deep")) cli_env = lp_envelope_preset(LP_ENVELOPE_DEEP);
        else if (!strcmp(preset,"unlimited")) cli_env = lp_envelope_preset(LP_ENVELOPE_UNLIMITED);
        else {
            fputs("turn: --envelope requires fast, standard, deep or unlimited\n", stderr);
            return 2;
        }
    }
    if (!user || !*user) user = "user";
    if (!session && !code_file && !verify_cmd) session = "session";
    if (watch_ids && (!read_only || (!receipt && !stream_receipt) || code_file || verify_cmd || write_back)) {
        fprintf(stderr,"turn: --watch-ids requires a read-only turn with a receipt\n");
        return 2;
    }
    /* Repair queries use the same witness selection as ordinary turns.
     * Scoping testimony never authorizes writing a candidate. */
    if (witness_ids && (!read_only || write_back)) {
        fprintf(stderr, "turn: --witness-ids selects evidence for --read turns only\n");
        return 2;
    }
    size_t prompt_n; uint8_t *prompt_text = said_text(argv[a], files, "prompt", &prompt_n);
    if (!prompt_text) return 1;

    Firmware fw = firmware_for(fwp, FW_PULL);
    int nscope = 0;
    lp_id *scope = witness_ids ? lp_parse_id_selection(witness_ids, &nscope) : NULL;
    if (witness_ids && !scope) {
        fprintf(stderr, "turn: expected a nonempty comma-separated list of distinct 32-digit hexadecimal witness IDs\n");
        free(prompt_text);
        return 2;
    }
    int nwatch = 0;
    lp_id *watch = watch_ids ? lp_parse_id_selection(watch_ids, &nwatch) : NULL;
    /* Watches are independent identity lookups, never indices into the prompt. */
    if (watch_ids && !watch) {
        fprintf(stderr,"turn: expected a nonempty comma-separated list of distinct 32-digit hexadecimal watch IDs\n");
        free(watch); free(scope); free(prompt_text);
        return 2;
    }
    FILE *rcp = receipt ? fopen(receipt, "wb") : NULL;
    if (receipt && !rcp) { fprintf(stderr, "the receipt %s: %s\n", receipt, strerror(errno)); free(watch); free(scope); free(prompt_text); return 1; }
    lp_program_cli_times = show_times;
    if (show_times || os_config()->times) setvbuf(stdout, NULL, _IONBF, 0);

    if (preset && (stream_receipt || rcp))
        fprintf(stream_receipt ? stdout : rcp,
                "{\"event\":\"envelope\",\"preset\":\"%s\",\"max_hops\":%u,\"max_db_probes\":%llu}\n",
                preset, cli_env.max_hops, (unsigned long long)cli_env.max_db_probes);
    LpForwardRequest req = {
        .conninfo = conninfo, .fw = &fw, .prompt_text = prompt_text, .prompt_len = prompt_n,
        .user = user, .session = session, .responder = "Laplace", .seed_value = seedv,
        .read_only = read_only, .temperature = -1.0,
        .watch_ids = watch, .nwatch = nwatch,
        .witness_scope = scope, .nwitness_scope = nscope, .witness_scoped = scope != NULL,
        .experiment_scope = scope != NULL,
        .envelope = &cli_env,
        .trace_out = stream_receipt ? NULL : stdout, .receipt_out = stream_receipt ? stdout : rcp,
        .code_path = code_file, .code_lang = code_lang, .verify_cmd = verify_cmd, .write_file = write_back
    };
    LpForwardResult res;
    int rc = lp_forward_execute(&req, &res);
    int discovery=fw.discover || (fw.discovery_rounds && scope && !code_file);
    if (req.receipt_out && (code_file || verify_cmd)) {
        lp_buf event={0};
        lp_buf_fmt(&event,"{\"event\":\"ooda_result\",\"rounds\":%d,\"verified\":%s,\"disposition\":",
                   res.ooda_rounds_run,res.ooda_verified?"true":"false");
        lp_json_cstr(&event,res.error[0]?res.error:res.disposition);
        if(!rc && res.ooda_verified){
            char id[33];
            lp_id_hex(&res.response_id,id);
            lp_buf_fmt(&event,",\"accepted_id\":\"%s\"",id);
            if(discovery && res.text_len){
                lp_buf_cstr(&event,",\"accepted_text\":");
                lp_json_str(&event,res.text,res.text_len);
            }
        }
        lp_buf_cstr(&event,"}\n");
        if(fwrite(event.b,1,event.n,req.receipt_out)!=event.n || fflush(req.receipt_out)) rc=2;
        lp_buf_free(&event);
    }
    if (!rc && stream_receipt && !code_file && !verify_cmd) {
        rc = lp_forward_write_work(stdout,&res);
    } else if (!stream_receipt && (code_file || verify_cmd)) {
        printf("OODA       rounds %d   verified %d   %s\n", res.ooda_rounds_run, res.ooda_verified, res.disposition);
        if(!rc && discovery && res.ooda_verified && res.text_len){
            if(fwrite(res.text,1,res.text_len,stdout)!=res.text_len) rc=1;
            if(res.text[res.text_len-1]!='\n') fputc('\n',stdout);
        }
    } else if (rc && res.error[0]) {
        fputs(res.error, stderr);
    }
    if (rcp) fclose(rcp);
    lp_forward_result_free(&res);
    free(watch);
    free(scope);
    free(prompt_text);
    return rc;
}
