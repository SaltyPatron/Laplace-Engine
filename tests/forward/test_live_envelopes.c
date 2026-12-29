#include "test_common.h"

/* An initialized connection with an explicit nonempty scope and no admitted
 * source must not fall back to the global vocabulary or manufacture edges. */
int test_abi_export_scope(const AbiVtable *abi){
    const char *conninfo = laplace_db();
    PGconn *pg = db_try(conninfo);
    if (!pg) { puts("[SKIP] PostgreSQL not reachable"); return 77; }
    printf("[INFO] Export scope: %s on %s\n", PQdb(pg), PQhost(pg));
    PQfinish(pg);
    char err[256] = "";
    LpEngineHandle *h = abi->init(conninfo, err, sizeof err);
    assert(h != NULL);
    test_abi_authority(abi, h);
    /* Exercise the step-zero deadline even on a warmed, populated backend. */
    lp_envelope short_env = lp_envelope_preset(LP_ENVELOPE_STANDARD);
    short_env.max_wall_us = 1;
    LpEngineTurnRequest brief = { .model_name="program", .prompt="How does lightning work?",
        .read_only=1, .envelope=&short_env };
    LpEngineTurnResponse response = { 0 };
    assert(abi->turn(h, &brief, &response) == 0);
    assert(response.work.truncated && response.work.exhausted_reason == LP_LIMIT_WALL_US);
    assert(response.text_len == 0 && response.nsteps == 0 && response.nshares == 0);
    assert(strncmp(response.disposition, "truncated:", 10) == 0);
    abi->turn_free(&response);
    puts("[PASS] Deadline before first emission returns no text, steps or shares");
    short_env = (lp_envelope){ .preset = LP_ENVELOPE_STANDARD, .max_db_probes = 1 };
    response = (LpEngineTurnResponse){0};
    assert(abi->turn(h, &brief, &response) == 0);
    assert(response.work.truncated && response.work.exhausted_reason == LP_LIMIT_DB_PROBES);
    assert(!response.text_len && !response.nsteps && !response.nshares);
    assert(strncmp(response.disposition, "truncated:", 10) == 0);
    abi->turn_free(&response);
    const char *label = "test-unadmitted-export-scope";
    lp_id missing = text_ref(CTX[0], (const uint8_t *)label, strlen(label)).id;
    LpEngineAuthorityScope scope = { .witnesses=&missing, .nwitnesses=1, .scoped=1,
        .capabilities=LP_CAP_READ | LP_CAP_EXPORT, .disposition=LP_DISPOSE_ALLOW };
    LpEngineMoldRequest req = { .out_path="laplace_unadmitted_export.gguf", .model_name="unadmitted",
        .authority=&scope, .max_vocab=16, .hidden_dim=32, .n_layers=1, .n_heads=1,
        .recipe_json="{\"name\":\"unadmitted\",\"hidden_size\":32,\"num_layers\":1,"
                     "\"vocab\":{\"size\":16,\"hops\":1,\"fanout\":4,\"seeds\":[\"lightning\"]},"
                     "\"layers\":[{\"heads\":[{\"op\":\"relation\",\"type\":\"*\"}],"
                     "\"ffn\":{\"op\":\"unary\"}}],\"lm_head\":{\"op\":\"trajectory\"}}" };
    assert(!os_exists(req.out_path));
    LpEngineMoldResponse out = { 0 };
    int rc = abi->mold_checkpoint(h, &req, &out);
    fprintf(stderr, "[DIAG] unadmitted scope rc=%d status=%d edges=%u %s\n", rc, out.status_code, out.n_edges, out.error);
    assert(rc == 1 && out.status_code == 1 && out.n_edges == 0 && !os_exists(req.out_path));
    assert(strstr(out.error, "zero substrate edges") || strstr(out.error, "zero vocabulary entities"));
    abi->free_fn(h);
    puts("[PASS] Scoped export with no evidence creates no checkpoint");
    return 0;
}


int test_live_envelopes(const AbiVtable *abi){
    const char *conninfo = laplace_db();
    PGconn *pg = db_try(conninfo);
    if (!pg) {
        puts("[SKIP] Live DB tests skipped (PostgreSQL not reachable)");
        return 77;
    }
    printf("[INFO] Connected to database %s on %s\n", PQdb(pg), PQhost(pg));

    static const char *CLEAN_NAMES[5] = { "test-2c-red", "test-2c-blue", "test-2c-icx", "ooda-monologue", "test-2c-chess" };
    test_cleanup_witnesses(pg, CLEAN_NAMES, 5);

    Ref r_light = text_ref(CTX[0], (const uint8_t *)"lightning", 9);
    Ref r_is    = text_ref(CTX[0], (const uint8_t *)"is", 2);
    Ref r_def   = text_ref(CTX[0], (const uint8_t *)"rapid atmospheric electrical discharge", 38);
    Ref r_trans = text_ref(CTX[0], (const uint8_t *)"transfers", 9);
    Ref r_chg   = text_ref(CTX[0], (const uint8_t *)"charge", 6);
    Ref r_atm   = text_ref(CTX[0], (const uint8_t *)"atmosphere", 10);
    Ref r_topic = text_ref(CTX[0], (const uint8_t *)"probe_topic", 11);
    Ref r_rel   = text_ref(CTX[0], (const uint8_t *)"rel", 3);
    Ref r_redv  = text_ref(CTX[0], (const uint8_t *)"red_secret", 10);
    Ref r_bluv  = text_ref(CTX[0], (const uint8_t *)"blue_secret", 11);

    Ref red_t[3][4] = {
        { r_light, r_is, r_def, { 0 } },
        { r_light, r_trans, r_chg, r_atm },
        { r_topic, r_rel, r_redv, { 0 } }
    };
    int red_np[3] = { 3, 4, 3 };
    static const char glue_obs[4][128] = {
        "How does this happen today",
        "How does it run there",
        "How does that move here",
        "How does one check now"
    };
    Ref blue_t[1][4] = { { r_topic, r_rel, r_bluv, { 0 } } };
    int blue_np[1] = { 3 };

    File f[2];
    test_build_witness_file(&f[0], "test-2c-red", red_t, red_np, 3, glue_obs, 4);
    test_build_witness_file(&f[1], "test-2c-blue", blue_t, blue_np, 1, NULL, 0);

    LoadWitness lw[2] = {
        { .id = f[0].trunk.id, .lineage = f[0].witness.id, .trust = f[0].trust, .has_lineage = 1 },
        { .id = f[1].trunk.id, .lineage = f[1].witness.id, .trust = f[1].trust, .has_lineage = 1 }
    };
    Fold *fold = fold_new(); fold_events(fold, f, 2);
    LoadStats ls = { 0 };
    assert(load(conninfo, 1, f, 2, &ls) == 0);
    fold_free(fold);
    assert(load_register(conninfo, 1, lw, 2, f, 2) == 0);
    assert(merge(conninfo, 1, &ls) == 0);
    free(f[0].ev.e); free(f[1].ev.e);

    /* 1. Verify salience_of ranks "lightning" higher than glue "How"/"does" */
    {
        const char *q = "How does lightning work?";
        lp_id occ[64]; size_t nocc = 0;
        text_occurrences(CTX[0], (const uint8_t *)q, strlen(q), occ, 64, &nocc);
        int nsal = 0;
        LpSalienceRow *sal = salience_of(pg, occ, (int)nocc, NULL, 0, &nsal);
        assert(sal && nsal > 0);
        lp_id w_how = text_ref(CTX[0], (const uint8_t *)"How", 3).id;
        lp_id w_does = text_ref(CTX[0], (const uint8_t *)"does", 4).id;
        double s_how = -1.0, s_does = -1.0, s_light = -1.0;
        for (int r = 0; r < nsal; r++) {
            if (lp_id_eq(&sal[r].id, &w_how)) s_how = sal[r].salience;
            if (lp_id_eq(&sal[r].id, &w_does)) s_does = sal[r].salience;
            if (lp_id_eq(&sal[r].id, &r_light.id)) s_light = sal[r].salience;
        }
        assert(s_light > s_how && s_light > s_does);
        free(sal);
        printf("[PASS] Live laplace_salience: lightning (%.3f) > How (%.3f), does (%.3f)\n", s_light, s_how, s_does);
    }

    /* 2. Cold and warm in-process DLL turn latency, probe accounting, attribution and scope isolation. */
    char err[256] = "";
    LpEngineHandle *h = abi->init(conninfo, err, sizeof err);
    assert(h != NULL);

    test_abi_authority(abi, h);

    /* Measure all three calls on one handle. A cold failure cannot earn a
     * pass from a warm retry, or hide a separate FAST failure. */
    lp_envelope fast_env = lp_envelope_preset(LP_ENVELOPE_STANDARD);
    lp_envelope tiny_env = lp_envelope_preset(LP_ENVELOPE_FAST);
    /* Native presets bound deterministic work only. This benchmark is
     * the caller of the ABI and owns its original 1 s and 100 ms deadlines. */
    fast_env.max_wall_us = 1000000;
    tiny_env.max_wall_us = 100000;
    int envelope_failed = 0;
    for (int run = 0; run < 3; run++) {
        const char *label = run == 0 ? "cold STANDARD" : run == 1 ? "warm STANDARD" : "warm FAST";
        const lp_envelope *limits = run == 2 ? &tiny_env : &fast_env;
        LpEngineAuthorityScope red_scope = {
            .witnesses = &f[0].trunk.id, .nwitnesses = 1, .scoped = 1,
            .capabilities = LP_CAP_READ, .disposition = LP_DISPOSE_ALLOW
        };
        LpEngineTurnRequest tr = {
            .model_name = "program", .prompt = "How does lightning work?", .read_only = 1,
            .authority = &red_scope, .envelope = limits
        };
        LpEngineTurnResponse resp = { 0 };
        int trc = abi->turn(h, &tr, &resp);
        int32_t sbp = 0;
        int outside_scope = 0;
        for (uint32_t i = 0; i < resp.nshares; i++) {
            sbp += resp.shares[i].share_bp;
            if (!lp_id_eq(&resp.shares[i].witness, &f[0].trunk.id)) outside_scope = 1;
        }
        int passed = trc == 0 && !resp.work.truncated && resp.text && resp.text_len &&
            strstr(resp.text, "rapid atmospheric electrical discharge") &&
            resp.work.wall_us <= limits->max_wall_us && resp.work.db_probes > 0 &&
            resp.work.db_probes <= (run == 2 ? 8 : 24) && !outside_scope && sbp == 10000;
        fprintf(stderr, "[%s] %s rc=%d wall_us=%llu probes=%llu rows=%llu share_bp=%d outside=%d disposition=%s\n",
                passed ? "PASS" : "FAIL", label, trc, (unsigned long long)resp.work.wall_us,
                (unsigned long long)resp.work.db_probes, (unsigned long long)resp.work.rows_scanned,
                sbp, outside_scope, resp.disposition);
        envelope_failed |= !passed;
        if (!passed) fprintf(stderr, "[DIAG] %s text=\"%s\"\n", label, resp.text ? resp.text : "");
        abi->turn_free(&resp);
    }
    if (envelope_failed) {
        abi->free_fn(h);
        test_cleanup_witnesses(pg, CLEAN_NAMES, 5);
        PQfinish(pg);
        return 1;
    }

    /* Witness isolation: Red vs Blue */
    {
        LpEngineAuthorityScope red_scope = {
            .witnesses = &f[0].trunk.id, .nwitnesses = 1, .scoped = 1,
            .capabilities = LP_CAP_READ, .disposition = LP_DISPOSE_ALLOW
        };
        LpEngineTurnRequest tr = { .prompt = "probe_topic", .read_only = 1, .authority = &red_scope };
        LpEngineTurnResponse resp = { 0 };
        assert(abi->turn(h, &tr, &resp) == 0);
        if (!resp.text || strstr(resp.text, "red_secret") == NULL || strstr(resp.text, "blue_secret") != NULL) {
            fprintf(stderr, "[DIAG] red isolation disp=\"%s\" err=\"%s\" text=\"%s\"\n",
                    resp.disposition, resp.error, resp.text ? resp.text : "");
        }
        assert(resp.text && strstr(resp.text, "red_secret") != NULL && strstr(resp.text, "blue_secret") == NULL);
        abi->turn_free(&resp);

        LpEngineAuthorityScope blue_scope = {
            .witnesses = &f[1].trunk.id, .nwitnesses = 1, .scoped = 1,
            .capabilities = LP_CAP_READ, .disposition = LP_DISPOSE_ALLOW
        };
        tr.authority = &blue_scope;
        assert(abi->turn(h, &tr, &resp) == 0);
        assert(resp.text && strstr(resp.text, "blue_secret") != NULL && strstr(resp.text, "red_secret") == NULL);
        abi->turn_free(&resp);
        printf("[PASS] Live witness isolation (#1708): Red vs Blue tenants strictly isolated\n");
    }

    /* Non-muted polysemy check across deductive & program firmwares */
    {
        LpEngineTurnRequest tr = { .model_name = "deductive", .prompt = "probe_topic", .read_only = 1 };
        LpEngineTurnResponse resp = { 0 };
        assert(abi->turn(h, &tr, &resp) == 0);
        assert(resp.text && resp.text_len > 0);
        abi->turn_free(&resp);
        printf("[PASS] Non-muted polysemous turn produced non-empty response under deductive firmware\n");
    }

    /* Refused metadata labels (Synset/vaframe) and ungrounded winners must not win under deductive firmware on real query */
    {
        LpEngineTurnRequest tr = { .model_name = "deductive", .prompt = "How does lightning work?", .read_only = 1, .envelope = &fast_env };
        LpEngineTurnResponse resp = { 0 };
        assert(abi->turn(h, &tr, &resp) == 0);
        assert(resp.text && resp.text_len > 0);
        assert(strstr(resp.text, "Synset") == NULL && strstr(resp.text, "vaframe") == NULL);
        assert(strstr(resp.text, "Honi") == NULL);
        assert(strstr(resp.text, "discharge") != NULL || strstr(resp.text, "light") != NULL);
        printf("[PASS] Live deductive turn grounded & filtered metadata labels (probes=%llu, wall=%.2f ms, text=\"%s\")\n",
               (unsigned long long)resp.work.db_probes, (double)resp.work.wall_us / 1000.0, resp.text);
        abi->turn_free(&resp);
    }


    /* Live np >= 4 N-ary interior/endpoint traversal under red_scope ([lightning, transfers, charge, atmosphere]) */
    {
        lp_envelope std_env = lp_envelope_preset(LP_ENVELOPE_STANDARD);
        LpEngineAuthorityScope red_scope = {
            .witnesses = &f[0].trunk.id, .nwitnesses = 1, .scoped = 1,
            .capabilities = LP_CAP_READ, .disposition = LP_DISPOSE_ALLOW
        };
        LpEngineTurnRequest ntr = {
            .model_name = "program",
            .prompt = "atmosphere",
            .read_only = 1,
            .authority = &red_scope,
            .envelope = &std_env
        };
        LpEngineTurnResponse nresp = { 0 };
        assert(abi->turn(h, &ntr, &nresp) == 0);
        if (!nresp.text || (strstr(nresp.text, "lightning") == NULL && strstr(nresp.text, "charge") == NULL)) {
            fprintf(stderr, "[DIAG] nary np>=4 disp=\"%s\" text=\"%s\"\n",
                    nresp.disposition, nresp.text ? nresp.text : "");
        }
        assert(nresp.text && (strstr(nresp.text, "lightning") != NULL || strstr(nresp.text, "charge") != NULL));
        printf("[PASS] Live np >= 4 N-ary peer traversal verified (text=\"%s\")\n", nresp.text);
        abi->turn_free(&nresp);
    }

    test_cleanup_witnesses(pg, CLEAN_NAMES, 5);

    abi->free_fn(h);
    PQfinish(pg);
    return 0;
}
