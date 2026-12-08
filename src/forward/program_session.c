/* Session turn witnessing, deterministic NDJSON receipts, and CLI commands (`laplace said`, `laplace turn`). */
#include "program_internal.h"

Ref lp_program_session_handle(const char *user, const char *session, Ref *who){
    *who = text_ref(CTX[0], (const uint8_t *)user, strlen(user));
    Ref sname = text_ref(CTX[0], (const uint8_t *)session, strlen(session));
    Ref hp[2] = { *who, sname }; hp[0].said = hp[1].said = 0;
    return said_tuple(compose(hp, 2, (uint8_t)((who->tier > sname.tier ? who->tier : sname.tier) + 1)));
}

Claim *lp_program_session_turns(PGconn *pg, const Firmware *fw, const lp_id *handle, int *nturn, int *ordinal){
    int have[3] = { 2, 0, 0 }, n = 0, cap = 0, kept = 0;
    lp_id part[3] = { *handle, *handle, *handle };
    Claim *tc = claims_like(pg, part, have, fw->fan, fw->k, &n, &cap);
    positions_of(pg, tc, n); lp_sort(tc, (size_t)n, sizeof(Claim), claim_by_position);
    *ordinal = 1;
    for (int i = 0; i < n; i++) {
        if (tc[i].np != 2 || memcmp(&tc[i].part[0], handle, 16)) continue;
        if (tc[i].position >= *ordinal) *ordinal = tc[i].position + 1;
        tc[kept++] = tc[i];
    }
    *nturn = kept; return tc;
}

int lp_program_turn_witness(PGconn *pg, const char *conninfo, Ref who, Ref by, Ref handle, Ref pr, Ref resp, int ordinal, LoadStats *ls, lp_id *turn_id){
    Ref tp[2] = { pr, resp }; tp[0].said = tp[1].said = 0;
    Ref turn = compose(tp, 2, ref_above(tp, 2));
    const lp_trust_class *uc = lp_trust_class_named("UserPromptContent"), *rc = lp_trust_class_named("ResponseContent");
    File f[2]; memset(f, 0, sizeof f);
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
    Fold *fold = fold_new(); fold_events(fold, f, 2);
    LoadWitness lw[2] = { { .id = u_trunk.id, .lineage = who.id, .trust = f[0].trust, .has_lineage = 1 }, { .id = r_trunk.id, .lineage = by.id, .trust = f[1].trust, .has_lineage = 1 } };
    int rc_ = (pg && lp_stage_publish_fast(pg, fold, lw, 2, f, 2, ls) == 0) ? 0
        : (load(conninfo, 1, f, 2, ls) || load_register(conninfo, 1, lw, 2, f, 2) || merge(conninfo, 1, ls));
    fold_free(fold);
    free(f[0].ev.e); free(f[1].ev.e);
    if (rc_) return 1;
    *turn_id = turn.id; return 0;
}

static void receipt_id(FILE *R, const char *key, const lp_id *id){ char h[33]; lp_id_hex(id, h); fprintf(R, ",\"%s\":\"%s\"", key, h); }
static void receipt_end(FILE *R){ fputs("}\n", R); fflush(R); }

void lp_program_receipt_resolve(FILE *R, const lp_id *firmware_id, const lp_id *program_id, const lp_id *prompt, const lp_id *response, const char *user, const char *session, int ordinal, int nturn){
    if (!R) return;
    fputs("{\"event\":\"resolve\"", R);
    if (firmware_id) receipt_id(R, "firmware_id", firmware_id);
    if (program_id) receipt_id(R, "program_id", program_id);
    receipt_id(R, "prompt", prompt); if (response) receipt_id(R, "response", response);
    fputs(",\"user\":", R); lp_fput_json(R, user); fputs(",\"session\":", R); lp_fput_json(R, session);
    fprintf(R, ",\"ordinal\":%d,\"turns_before\":%d", ordinal, nturn); receipt_end(R);
}

void lp_program_receipt_step(FILE *R, int step, const char *kind, const lp_id *id, const char *text, double grounds, int continuity, double confidence){
    if (!R) return;
    fprintf(R, "{\"event\":\"step\",\"step\":%d,\"kind\":", step); lp_fput_json(R, kind); receipt_id(R, "id", id);
    fputs(",\"text\":", R); lp_fput_json(R, text);
    fprintf(R, ",\"grounds\":%.6g,\"continuity\":%d,\"confidence\":%.6g", grounds, continuity, confidence); receipt_end(R);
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
    fputs("{\"event\":\"witness\",\"witnessed\":true", R); receipt_id(R, "turn", turn); receipt_id(R, "response", response);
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

int cmd_said(int argc, char **argv){
    const char *conninfo = laplace_db(), *fwp = NULL, *user = getenv("USER"), *session = NULL, *by = "Laplace", *receipt = NULL; int files = 0;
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
    free(tc); PQfinish(pg);
    lp_id program_id = lp_program_compute_program_id(CTX[0], &pr.id, &fw.id.image_id, &handle.id, held > 0 ? held : held ? 0 : ordinal);
    char ti[33], pi[33], ri[33]; lp_id_hex(&turn.id, ti); lp_id_hex(&pr.id, pi); lp_id_hex(&resp.id, ri);
    printf("RESOLVE    prompt %s, tier %d; response %s, tier %d; session \"%s\" of %s, %d turn%s before it\n", pi, pr.tier, ri, resp.tier, session, user, nturn, nturn == 1 ? "" : "s");
    lp_program_receipt_resolve(rcp, &fw.id.image_id, &program_id, &pr.id, &resp.id, user, session, held > 0 ? held : held ? 0 : ordinal, nturn);
    if (held) {
        if (held > 0) printf("WITNESS    turn %s is held by the session, at %d: nothing is witnessed again\n", ti, held);
        else printf("WITNESS    turn %s is held by the session: nothing is witnessed again\n", ti);
        lp_program_receipt_unwitnessed(rcp, &turn.id, held, "the turn is held by the session: nothing is witnessed again");
    } else {
        LoadStats ls = { 0 }; lp_id id;
        if (lp_program_turn_witness(NULL, conninfo, who, speaker, handle, pr, resp, ordinal, &ls, &id)) { if (rcp) fclose(rcp); free(prompt); free(response); return 1; }
        printf("WITNESS    turn %s, at %d in the session: %llu entities new, the user's [session, turn] and %s's [response, prompt]\n", ti, ordinal, (unsigned long long)ls.ent_rows, by);
        lp_program_receipt_witnessed(rcp, &id, &resp.id, ordinal, (unsigned long long)ls.ent_rows);
    }
    printf("\ntotal %.1f ms\n", (now() - T) * 1000);
    if (rcp) fclose(rcp); free(prompt); free(response); return 0;
}

int cmd_turn(int argc, char **argv){
    const char *conninfo = laplace_db(), *fwp = NULL, *user = getenv("USER"), *session = NULL, *receipt = NULL;
    const char *code_file = NULL, *code_lang = "c", *verify_cmd = NULL;
    int read_only = 0, files = 0, write_back = 0; long long seedv = -1;
    int a = opts(argc, argv, (const Opt[]){
        { .flag = "-d", .kind = 's', .at = &conninfo },
        { .flag = "--firmware", .kind = 's', .at = &fwp },
        { .flag = "--as", .kind = 's', .at = &user },
        { .flag = "--session", .kind = 's', .at = &session },
        { .flag = "--seed", .kind = 'l', .at = &seedv },
        { .flag = "--read", .kind = 'b', .at = &read_only },
        { .flag = "--files", .kind = 'b', .at = &files },
        { .flag = "--receipt", .kind = 's', .at = &receipt },
        { .flag = "--code-file", .kind = 's', .at = &code_file },
        { .flag = "--lang", .kind = 's', .at = &code_lang },
        { .flag = "--verify-cmd", .kind = 's', .at = &verify_cmd },
        { .flag = "--write", .kind = 'b', .at = &write_back },
        { 0 }
    });
    if (a + 1 != argc) {
        fprintf(stderr, "usage: laplace turn [-d conninfo] [--firmware FILE] [--as USER] [--session NAME] [--seed N] [--read] [--files] [--receipt FILE] [--code-file FILE] [--lang LANG] [--verify-cmd CMD] [--write] prompt\n");
        return 2;
    }
    if (!user || !*user) user = "user";
    if (!session) session = "session";
    size_t prompt_n; uint8_t *prompt_text = said_text(argv[a], files, "prompt", &prompt_n);
    if (!prompt_text) return 1;

    Firmware fw = firmware_for(fwp, FW_PULL);
    FILE *rcp = receipt ? fopen(receipt, "wb") : NULL;
    if (receipt && !rcp) { fprintf(stderr, "the receipt %s: %s\n", receipt, strerror(errno)); free(prompt_text); return 1; }
    if (getenv("LAPLACE_TIMES")) setvbuf(stdout, NULL, _IONBF, 0);

    lp_envelope cli_env = lp_envelope_preset(LP_ENVELOPE_STANDARD);
    cli_env.max_wall_us = 10000000;
    if (fw.emit > (int)cli_env.max_tokens_out) cli_env.max_tokens_out = (uint32_t)fw.emit;
    const char *unbounded = getenv("LAPLACE_UNBOUNDED");
    LpForwardRequest req = {
        .conninfo = conninfo, .fw = &fw, .prompt_text = prompt_text, .prompt_len = prompt_n,
        .user = user, .session = session, .responder = "Laplace", .seed_value = seedv,
        .read_only = read_only, .temperature = -1.0,
        .envelope = (unbounded && *unbounded) ? NULL : &cli_env,
        .trace_out = stdout, .receipt_out = rcp,
        .code_path = code_file, .code_lang = code_lang, .verify_cmd = verify_cmd, .write_file = write_back
    };
    LpForwardResult res;
    int rc = lp_forward_execute(&req, &res);
    if (code_file || verify_cmd) {
        printf("OODA       rounds %d   verified %d   %s\n", res.ooda_rounds_run, res.ooda_verified, res.disposition);
    } else if (rc && res.error[0]) {
        fputs(res.error, stderr);
    }
    if (rcp) fclose(rcp);
    lp_forward_result_free(&res);
    free(prompt_text);
    return rc;
}
