#include "test_common.h"

/* Keep the subject and the requested relation distinct under a restricted
 * vocabulary. Resolve all registered editions on this database. The caller
 * uses the same Engine handle for the subsequent unrestricted checks. */
static void check_dictionary_scope(PGconn *pg, const AbiVtable *abi, LpEngineHandle *h){
    Args args = {0};
    PGresult *names = db_call(pg, LP_SQL_WITNESSES_NAMED, &args);
    args_free(&args);
    lp_id *ids = calloc((size_t)PQntuples(names) + 1, sizeof *ids);
    assert(ids);
    int n = 0;
    for (int row = 0; row < PQntuples(names); ++row) {
        if (!PQgetisnull(names, row, 4) && !strcmp(PQgetvalue(names, row, 4), "Open English WordNet"))
            ids[n++] = *col_id(names, row, 0);
    }
    PQclear(names);
    if (!n) {
        puts("[SKIP] Dictionary scope requires Open English WordNet");
        free(ids);
        return;
    }
    const LpEngineAuthorityScope scope = { .witnesses=ids, .nwitnesses=n, .scoped=1,
        .capabilities=LP_CAP_READ, .disposition=LP_DISPOSE_ALLOW };
    static const struct { const char *prompt, *expected; } checks[] = {
        { "Who is Sherlock Holmes?", "fictitious detective" },
        { "Who is the partner of Sherlock Holmes?", NULL },
        { "Who is the painter of Sherlock Holmes?", NULL }
    };
    lp_envelope standard = lp_envelope_preset(LP_ENVELOPE_STANDARD);
    for (size_t i = 0; i < sizeof checks / sizeof *checks; ++i) {
        const LpEngineChatMessage msg = { .role="user", .content=checks[i].prompt };
        LpEngineTurnRequest req = { .model_name="program", .messages=&msg, .nmessages=1,
            .read_only=1, .authority=&scope, .envelope=&standard };
        LpEngineTurnResponse out = {0};
        int rc = abi->turn(h, &req, &out);
        int ok = !rc && !out.work.truncated && (checks[i].expected
            ? out.text && strstr(out.text, checks[i].expected) != NULL
            : !out.text_len && strstr(out.disposition, "abstained:") != NULL);
        fprintf(stderr, "[%s] dictionary scope %s rc=%d trunc=%u probes=%llu wall_us=%llu %s %s\n",
            ok ? "PASS" : "FAIL", checks[i].prompt, rc, (unsigned)out.work.truncated,
            (unsigned long long)out.work.db_probes, (unsigned long long)out.work.wall_us,
            out.disposition, out.text ? out.text : "");
        abi->turn_free(&out);
        assert(ok);
    }
    free(ids);
}

int test_live_regressions(const AbiVtable *abi){
    const char *conninfo = laplace_db();
    PGconn *pg = db_try(conninfo);
    if (!pg) {
        puts("[SKIP] Live regression tests skipped (PostgreSQL not reachable)");
        return 77;
    }
    printf("[INFO] Live regressions connected to %s on %s\n", PQdb(pg), PQhost(pg));
    char err[256] = "";
    LpEngineHandle *h = abi->init(conninfo, err, sizeof err);
    assert(h != NULL);

    /* Regression: OpenAI messages[] STANDARD budget + direct_support gloss ranking (#31 / converse parity) */
    {
        lp_id w_hound = text_ref(CTX[0], (const uint8_t *)"hound", 5).id;
        int nhound = 0;
        Hold *hhound = holds_capped_scoped(pg, &w_hound, 1, 256, 1, 1, NULL, 0, 0, NULL, &nhound);
        holds_free(hhound, nhound);
        if (nhound == 0) {
            printf("[SKIP] Populated-corpus hound/wolf/mold regressions skipped (lexical corpus not yet seeded)\n");
        } else {
        lp_envelope std_env = lp_envelope_preset(LP_ENVELOPE_STANDARD);
        const LpEngineChatMessage hound_msgs[1] = { { .role = "user", .content = "what is a hound" } };
        LpEngineTurnRequest htr = {
            .model_name = "program",
            .messages = hound_msgs,
            .nmessages = 1,
            .read_only = 1,
            .envelope = &std_env
        };
        LpEngineTurnResponse hresp = { 0 };
        int hrc = abi->turn(h, &htr, &hresp);
        int hound_ok = (hrc == 0 && hresp.work.truncated == 0 && hresp.text && hresp.text_len > 0 &&
                        (strstr(hresp.text, "dog") != NULL || strstr(hresp.text, "hunting") != NULL));
        if (!hound_ok) {
            fprintf(stderr, "[DIAG] hound STANDARD hrc=%d trunc=%u wall_us=%llu probes=%llu disp=\"%s\" text=\"%s\"\n",
                    hrc, (unsigned)hresp.work.truncated, (unsigned long long)hresp.work.wall_us,
                    (unsigned long long)hresp.work.db_probes, hresp.disposition, hresp.text ? hresp.text : "");
            fflush(stderr);
        }
        assert(hound_ok);
        printf("[PASS] Regression hound STANDARD non-truncated (wall=%.2f ms, text=\"%s\")\n",
               (double)hresp.work.wall_us / 1000.0, hresp.text);
        abi->turn_free(&hresp);

        /* A direct taxonomic path proves inclusion. A rejected classification
         * also needs the supporting ancestor paths, within a declared budget. */
        {
            const struct { const char *prompt, *prefix; int preset; } taxonomy[] = {
                { "Is a whale a mammal?", "Yes", LP_ENVELOPE_STANDARD },
                { "Is a whale a fish?", "No", LP_ENVELOPE_DEEP },
                { "Is a whale a blorp?", NULL, LP_ENVELOPE_DEEP }
            };
            for (size_t i = 0; i < sizeof taxonomy / sizeof taxonomy[0]; i++) {
                lp_envelope env = lp_envelope_preset(taxonomy[i].preset);
                const LpEngineChatMessage msg = { .role = "user", .content = taxonomy[i].prompt };
                LpEngineTurnRequest req = { .model_name = "program", .messages = &msg,
                    .nmessages = 1, .read_only = 1, .envelope = &env };
                LpEngineTurnResponse res = {0};
                int rc = abi->turn(h, &req, &res);
                const char *prefix = taxonomy[i].prefix;
                int ok = !rc && !res.work.truncated && res.work.hops <= env.max_hops &&
                    res.work.db_probes <= std_env.max_db_probes &&
                    (prefix ? res.text && !strncmp(res.text, prefix, strlen(prefix)) && res.work.hops
                            : !res.text_len && strstr(res.disposition, "abstained:"));
                fprintf(stderr, "[%s] taxonomy[%zu] probes=%llu hops=%u %s %s\n",
                        ok ? "PASS" : "DIAG", i, (unsigned long long)res.work.db_probes,
                        (unsigned)res.work.hops, res.disposition, res.text ? res.text : "");
                assert(ok);
                abi->turn_free(&res);
            }
        }

        {
            const LpEngineChatMessage dog_msgs[1] = { { .role = "user", .content = "What is a dog?" } };
            LpEngineTurnRequest dtr = { .model_name = "program", .messages = dog_msgs, .nmessages = 1, .read_only = 1, .envelope = &std_env };
            LpEngineTurnResponse dresp = { 0 };
            int drc = abi->turn(h, &dtr, &dresp);
            int dog_ok = (drc == 0 && dresp.work.truncated == 0 && dresp.text &&
                          (strstr(dresp.text, "Canis") != NULL || strstr(dresp.text, "domesticated") != NULL));
            if (!dog_ok) fprintf(stderr, "[DIAG] dog STANDARD drc=%d trunc=%u reason=%d wall_us=%llu probes=%llu rows=%llu disp=\"%s\" text=\"%s\"\n",
                                 drc, (unsigned)dresp.work.truncated, dresp.work.exhausted_reason,
                                 (unsigned long long)dresp.work.wall_us, (unsigned long long)dresp.work.db_probes,
                                 (unsigned long long)dresp.work.rows_scanned, dresp.disposition, dresp.text ? dresp.text : "");
            assert(dog_ok);
            printf("[PASS] Regression dog STANDARD (wall=%.2f ms, text=\"%s\")\n", (double)dresp.work.wall_us / 1000.0, dresp.text);
            abi->turn_free(&dresp);

            /* A witnessed compound is one lexical source. A narrower
             * descendant is not an intersection of its component words. */
            const struct { const char *prompt, *genus; } compounds[] = {
                {"What is a domestic dog?", "genus Canis"},
                {"What is a domestic cat?", "genus Felis"}
            };
            for(size_t i=0; i<sizeof compounds/sizeof compounds[0]; i++){
                const LpEngineChatMessage msg={.role="user",.content=compounds[i].prompt};
                LpEngineTurnRequest req=dtr;
                req.messages=&msg;
                LpEngineTurnResponse result={0};
                int rc=abi->turn(h,&req,&result);
                int ok=!rc && !result.work.truncated && result.text && strstr(result.text,compounds[i].genus);
                fprintf(stderr,"[%s] compound sense %s -> %s (probes=%llu wall=%.2f ms)\n",
                        ok?"PASS":"FAIL",msg.content,result.text?result.text:"",
                        (unsigned long long)result.work.db_probes,(double)result.work.wall_us/1000.0);
                abi->turn_free(&result);
                assert(ok);
            }

            const LpEngineChatMessage fr_msgs[1] = { { .role = "user", .content = "What is the capital of France?" } };
            LpEngineTurnRequest ftr = { .model_name = "program", .messages = fr_msgs, .nmessages = 1, .read_only = 1, .envelope = &std_env };
            LpEngineTurnResponse fresp = { 0 };
            int frc = abi->turn(h, &ftr, &fresp);
            int fr_ok = (frc == 0 && fresp.work.truncated == 0 && fresp.text && strcmp(fresp.text, "Paris") == 0);
            if (!fr_ok) fprintf(stderr, "[DIAG] france STANDARD frc=%d trunc=%u reason=%d wall_us=%llu disp=\"%s\" text=\"%s\"\n",
                                frc, (unsigned)fresp.work.truncated, fresp.work.exhausted_reason,
                                (unsigned long long)fresp.work.wall_us, fresp.disposition, fresp.text ? fresp.text : "");
            assert(fr_ok);
            printf("[PASS] Regression capital of France == Paris (wall=%.2f ms)\n", (double)fresp.work.wall_us / 1000.0);
            abi->turn_free(&fresp);

            /* UPOS tie-weight + CILI spec ∩ gloss convergence regression: equal-confidence
             * NOUN/ADJ tie on "canine" preserves the head noun anchor and converges via
             * spec(canine) ∩ gloss(domesticated) onto "dog" (never the 1-of-2 modifier gloss). */
            const LpEngineChatMessage can_msgs[1] = { { .role = "user", .content = "What is a domesticated canine?" } };
            LpEngineTurnRequest cantr = { .model_name = "program", .messages = can_msgs, .nmessages = 1, .read_only = 1, .envelope = &std_env };
            LpEngineTurnResponse canresp = { 0 };
            int canrc = abi->turn(h, &cantr, &canresp);
            int can_ok = (canrc == 0 && canresp.work.truncated == 0 &&
                          canresp.text && strstr(canresp.text, "converted or adapted") == NULL &&
                          (strstr(canresp.text, "dog") != NULL || strstr(canresp.text, "Canis") != NULL));
            if (!can_ok) fprintf(stderr, "[DIAG] domesticated canine canrc=%d disp=\"%s\" text=\"%s\"\n",
                                 canrc, canresp.disposition, canresp.text ? canresp.text : "");
            assert(can_ok);
            printf("[PASS] Regression compound-anchor CILI spec∩gloss (domesticated canine -> \"%s\", wall=%.2f ms)\n",
                   canresp.text ? canresp.text : "", (double)canresp.work.wall_us / 1000.0);
            abi->turn_free(&canresp);

            const LpEngineChatMessage fl_msgs[1] = { { .role = "user", .content = "What is a flightless bird?" } };
            LpEngineTurnRequest fltr = { .model_name = "program", .messages = fl_msgs, .nmessages = 1, .read_only = 1, .envelope = &std_env };
            LpEngineTurnResponse flresp = { 0 };
            int flrc = abi->turn(h, &fltr, &flresp);
            int fl_ok = (flrc == 0 && flresp.work.truncated == 0 && flresp.text && strstr(flresp.text, "ratite") != NULL);
            if (!fl_ok) fprintf(stderr, "[DIAG] flightless bird flrc=%d disp=\"%s\" text=\"%s\"\n",
                                flrc, flresp.disposition, flresp.text ? flresp.text : "");
            assert(fl_ok);
            printf("[PASS] Regression compound-anchor intersection (flightless bird -> \"%s\", wall=%.2f ms)\n",
                   flresp.text, (double)flresp.work.wall_us / 1000.0);
            abi->turn_free(&flresp);
        }

        static const int32_t ENVS[3] = { LP_ENVELOPE_STANDARD, LP_ENVELOPE_DEEP, LP_ENVELOPE_UNLIMITED };
        const LpEngineChatMessage light_msgs[1] = { { .role = "user", .content = "How does lightning work?" } };
        for (size_t ei = 0; ei < 3; ei++) {
            lp_envelope lenv = lp_envelope_preset(ENVS[ei]);
            LpEngineTurnRequest ltr = {
                .model_name = "program",
                .messages = light_msgs,
                .nmessages = 1,
                .read_only = 1,
                .envelope = &lenv
            };
            LpEngineTurnResponse lresp = { 0 };
            int lrc = abi->turn(h, &ltr, &lresp);
            int light_ok = (lrc == 0 && lresp.work.truncated == 0 && lresp.text && lresp.text_len > 0 &&
                            (strstr(lresp.text, "electric discharge") != NULL || strstr(lresp.text, "discharge") != NULL || strstr(lresp.text, "light") != NULL) &&
                            strstr(lresp.text, "(physics) a manifestation of energy") == NULL);
            if (!light_ok) {
                fprintf(stderr, "[DIAG] lightning env=%d lrc=%d trunc=%u wall_us=%llu disp=\"%s\" text=\"%s\"\n",
                        (int)ENVS[ei], lrc, (unsigned)lresp.work.truncated,
                        (unsigned long long)lresp.work.wall_us, lresp.disposition,
                        lresp.text ? lresp.text : "");
                fflush(stderr);
            }
            assert(light_ok);
            printf("[PASS] Regression lightning env=%d (wall=%.2f ms, text=\"%s\")\n",
                   (int)ENVS[ei], (double)lresp.work.wall_us / 1000.0, lresp.text);
            abi->turn_free(&lresp);
        }

        /* Multi-clause compositional synthesis across 2 anchors with stateful RECOUPLE */
        {
            const LpEngineChatMessage cmp_msgs[1] = { { .role = "user", .content = "Compare a hound and a wolf" } };
            LpEngineTurnRequest ctr = {
                .model_name = "program",
                .messages = cmp_msgs,
                .nmessages = 1,
                .read_only = 1,
                .envelope = &std_env
            };
            LpEngineTurnResponse cresp = { 0 };
            int crc = abi->turn(h, &ctr, &cresp);
            int has_wolf = cresp.text && (strstr(cresp.text, "wolf") != NULL || strstr(cresp.text, "canine") != NULL || strstr(cresp.text, "packs") != NULL);
            int has_hound = cresp.text && (strstr(cresp.text, "hound") != NULL || strstr(cresp.text, "dog") != NULL || strstr(cresp.text, "hunting") != NULL);
            if (crc != 0 || cresp.work.truncated != 0 || !has_wolf || !has_hound) {
                fprintf(stderr, "[DIAG] compare hound/wolf crc=%d trunc=%u wall_us=%llu disp=\"%s\" text=\"%s\"\n",
                        crc, (unsigned)cresp.work.truncated, (unsigned long long)cresp.work.wall_us,
                        cresp.disposition, cresp.text ? cresp.text : "");
            }
            assert(crc == 0 && cresp.work.truncated == 0 && has_wolf && has_hound);
            printf("[PASS] Live multi-clause compositional synthesis (hound+wolf, wall=%.2f ms, text=\"%s\")\n",
                   (double)cresp.work.wall_us / 1000.0, cresp.text);
            abi->turn_free(&cresp);
        }

        /* Honest epistemic abstention: zero softmax hallucination on unknown obligations or ungrounded relations */
        {
            static const char *const ABSTAIN_PROMPTS[5] = {
                "What is the capital of Zorgblax?",
                "What is Zorgblax?",
                "What is the capital of Mars?",
                "What is the capital of banana?",
                "Did Napoleon invent TCP/IP?"
            };
            for (size_t ai = 0; ai < 5; ai++) {
                const LpEngineChatMessage amsgs[1] = { { .role = "user", .content = ABSTAIN_PROMPTS[ai] } };
                LpEngineTurnRequest atr = {
                    .model_name = "program",
                    .messages = amsgs,
                    .nmessages = 1,
                    .read_only = 1,
                    .envelope = &std_env
                };
                LpEngineTurnResponse aresp = { 0 };
                int arc = abi->turn(h, &atr, &aresp);
                int abstained_ok = (arc == 0 && aresp.work.truncated == 0 &&
                                    aresp.text_len == 0 && (!aresp.text || aresp.text[0] == '\0') &&
                                    strstr(aresp.disposition, "abstained:") != NULL);
                if (!abstained_ok) {
                    fprintf(stderr, "[DIAG] abstain[%zu] \"%s\" arc=%d trunc=%u len=%zu disp=\"%s\" text=\"%s\"\n",
                            ai, ABSTAIN_PROMPTS[ai], arc, (unsigned)aresp.work.truncated,
                            aresp.text_len, aresp.disposition, aresp.text ? aresp.text : "");
                    fflush(stderr);
                }
                assert(abstained_ok);
                printf("[PASS] Honest epistemic abstention[%zu] \"%s\" -> disp=\"%s\" (probes=%llu, wall=%.2f ms)\n",
                       ai, ABSTAIN_PROMPTS[ai], aresp.disposition,
                       (unsigned long long)aresp.work.db_probes, (double)aresp.work.wall_us / 1000.0);
                abi->turn_free(&aresp);
            }
        }


        /* Conversational greeting & SELF identity regressions (no P_FOLLOW hijack or ISO-639 Honi leak) */
        {
            const LpEngineChatMessage hi_msgs[1] = { { .role = "user", .content = "Hello" } };
            LpEngineTurnRequest tr = { .model_name = "program", .messages = hi_msgs, .nmessages = 1, .read_only = 1, .envelope = &std_env };
            LpEngineTurnResponse resp = { 0 };
            assert(abi->turn(h, &tr, &resp) == 0 && !resp.work.truncated && resp.text && strstr(resp.text, "greeting") != NULL);
            printf("[PASS] Regression greeting Hello (wall=%.2f ms, text=\"%s\")\n", (double)resp.work.wall_us / 1000.0, resp.text);
            abi->turn_free(&resp);

            const LpEngineChatMessage who_msgs[1] = { { .role = "user", .content = "Who are you?" } };
            tr.messages = who_msgs;
            assert(abi->turn(h, &tr, &resp) == 0 && !resp.work.truncated && resp.text && strcmp(resp.text, "Laplace") == 0);
            printf("[PASS] Regression SELF identity Who are you? == Laplace (wall=%.2f ms)\n", (double)resp.work.wall_us / 1000.0);
            abi->turn_free(&resp);

            const LpEngineChatMessage how_msgs[1] = { { .role = "user", .content = "How are you?" } };
            tr.messages = how_msgs;
            assert(abi->turn(h, &tr, &resp) == 0 && !resp.work.truncated);
            assert(!resp.text || (strstr(resp.text, "Honi") == NULL && strstr(resp.text, "how_Hani_CN") == NULL && strstr(resp.text, "2009-07-29") == NULL));
            printf("[PASS] Regression ISO-639/CLDR homograph gated on How are you? (wall=%.2f ms, text=\"%s\")\n",
                   (double)resp.work.wall_us / 1000.0, resp.text ? resp.text : "");
            abi->turn_free(&resp);

            /* Epistemic provenance queries (CILI-bound provenance_reading) */
            lp_envelope deep_env = lp_envelope_preset(LP_ENVELOPE_DEEP);
            tr.envelope = &deep_env;
            const LpEngineChatMessage told_msgs[1] = { { .role = "user", .content = "Who told you the capital of France is Paris?" } };
            tr.messages = told_msgs;
            assert(abi->turn(h, &tr, &resp) == 0 && !resp.work.truncated && resp.text &&
                   (strstr(resp.text, "WordNet") != NULL || strstr(resp.text, "Wordnet") != NULL));
            printf("[PASS] Regression epistemic witness lookup (wall=%.2f ms, text=\"%s\")\n",
                   (double)resp.work.wall_us / 1000.0, resp.text);
            abi->turn_free(&resp);

            const LpEngineChatMessage know_msgs[1] = { { .role = "user", .content = "How do you know the capital of France is Paris?" } };
            tr.messages = know_msgs;
            assert(abi->turn(h, &tr, &resp) == 0 && !resp.work.truncated && resp.text &&
                   strstr(resp.text, "attested by") != NULL && strstr(resp.text, "standing") != NULL);
            printf("[PASS] Regression epistemic standing provenance (wall=%.2f ms, text=\"%s\")\n",
                   (double)resp.work.wall_us / 1000.0, resp.text);
            abi->turn_free(&resp);
        }

        /* Unified COUPLE/LAYER catalog convergence regressions (1-hop, 2-hop conjunctive,
         * description∩entity convergence, and adversarial control) */
        {
            lp_envelope deep_env = lp_envelope_preset(LP_ENVELOPE_DEEP);
            lp_id w_q41567 = text_ref(CTX[0], (const uint8_t *)"Q41567", 6).id;
            uint8_t has_wd = 0;
            posting_stats_of(pg, &w_q41567, 1, NULL, &has_wd, NULL);
            if (has_wd) {
                static const struct { const char *prompt; const char *expect; int abstain; } WD_CASES[] = {
                    { "Who wrote Hamlet?", "Shakespeare", 0 },
                    { "Who is the author of Hamlet?", "Shakespeare", 0 },
                    { "What is the chemical symbol for gold?", "Au", 0 },
                    { "Which city is France's capital?", "Paris", 0 },
                    { "What is the capital of France?", "Paris", 0 },
                    { "What is the capital of Germany?", "Berlin", 0 },
                    { "What was the capital of Germany in 1980?", "Bonn", 0 },
                    { "What is the capital of Frxqzbvv?", NULL, 1 },
                    { "Paris is the capital of which country?", "France", 0 },
                    { "What is the official language of France?", "French", 0 },
                    { "What is the official language of the country whose capital is Paris?", "French", 0 },
                    { "What is the official language of the planet whose capital is Paris?", NULL, 1 },
                    { "What is the women's college in Cambridge, Massachusetts?", "Radcliffe College", 0 }
                };
                for (size_t wi = 0; wi < sizeof WD_CASES / sizeof WD_CASES[0]; wi++) {
                    const LpEngineChatMessage wmsgs[1] = { { .role = "user", .content = WD_CASES[wi].prompt } };
                    LpEngineTurnRequest wtr = { .model_name = "program", .messages = wmsgs, .nmessages = 1, .read_only = 1, .envelope = &deep_env };
                    LpEngineTurnResponse wresp = { 0 };
                    int wrc = abi->turn(h, &wtr, &wresp);
                    int ok = 0;
                    if (WD_CASES[wi].abstain) {
                        ok = (wrc == 0 && !wresp.work.truncated && wresp.text_len == 0 &&
                              strstr(wresp.disposition, "abstained:") != NULL);
                    } else {
                        ok = (wrc == 0 && !wresp.work.truncated && wresp.text &&
                              strstr(wresp.text, WD_CASES[wi].expect) != NULL);
                    }
                    if (!ok) {
                        fprintf(stderr, "[DIAG] unified_layer[%zu] \"%s\" wrc=%d trunc=%u disp=\"%s\" text=\"%s\"\n",
                                wi, WD_CASES[wi].prompt, wrc, (unsigned)wresp.work.truncated,
                                wresp.disposition, wresp.text ? wresp.text : "");
                        fflush(stderr);
                    }
                    assert(ok);
                    printf("[PASS] Regression unified_layer[%zu] \"%s\" -> \"%s\" (wall=%.2f ms)\n",
                           wi, WD_CASES[wi].prompt, wresp.text ? wresp.text : "",
                           (double)wresp.work.wall_us / 1000.0);
                    abi->turn_free(&wresp);
                }
            }
        }

        /* Dialogue response_predicate grounding regression (prosocial-dialog guiding_utterance) */
        {
            lp_envelope deep_env = lp_envelope_preset(LP_ENVELOPE_DEEP);
            lp_id w_guide = text_ref(CTX[0], (const uint8_t *)"guiding_utterance", 17).id;
            uint8_t has_gu = 0;
            posting_stats_of(pg, &w_guide, 1, NULL, &has_gu, NULL);
            if (has_gu) {
                const LpEngineChatMessage dlg_msgs[1] = {
                    { .role = "user", .content = "Life is all about trying to become better than you were yesterday." }
                };
                LpEngineTurnRequest dtr = { .model_name = "program", .messages = dlg_msgs, .nmessages = 1, .read_only = 1, .envelope = &deep_env };
                LpEngineTurnResponse dresp = { 0 };
                int drc = abi->turn(h, &dtr, &dresp);
                int dlg_ok = (drc == 0 && !dresp.work.truncated && dresp.text &&
                              (strstr(dresp.text, "respect") != NULL || strstr(dresp.text, "dignity") != NULL || strstr(dresp.text, "agree") != NULL));
                if (!dlg_ok) {
                    fprintf(stderr, "[DIAG] dialogue guiding_utterance drc=%d disp=\"%s\" text=\"%s\"\n",
                            drc, dresp.disposition, dresp.text ? dresp.text : "");
                    fflush(stderr);
                }
                assert(dlg_ok);
                printf("[PASS] Regression dialogue guiding_utterance (wall=%.2f ms, text=\"%s\")\n",
                       (double)dresp.work.wall_us / 1000.0, dresp.text);
                abi->turn_free(&dresp);
            }
        }

        /* Multi-hop premise state tracking, UD lemma deduction, CILI kinship algebra,
         * and coordinated-interrogative abstention regressions (Run #0 -> Run #2b locks). */
        {
            lp_envelope deep_env = lp_envelope_preset(LP_ENVELOPE_DEEP);
            static const struct { const char *prompt; const char *expect; int abstain; } MH_CASES[] = {
                { "Mary got the milk there. John moved to the bedroom. Mary travelled to the hallway. Where is the milk?", "hallway", 0 },
                { "Mary travelled to the bathroom. Mary got the football. Mary went back to the kitchen. Mary journeyed to the garden. Where was the football before the garden?", "kitchen", 0 },
                { "The key is in the box. The box is in the bag. John picked up the bag. John went to the garden. Where is the key?", "garden", 0 },
                { "The key is in the bag. John picked up the bag. John went to the station. John dropped the bag. John went to the office. Where is the key?", "station", 0 },
                { "The key is in the bag. John picked up the bag. John went to the station. John went to the garden. Where was the key before the garden?", "station", 0 },
                { "The key is in the drawer. The drawer is in the cabinet. The cabinet is in the drawer. Where is the key?", NULL, 1 },
                { "Alice has 17 boxes. She gives four to Bob and buys two more. How many boxes does Alice have?", "15", 0 },
                { "Laura es la hija de David. Marcos es el hijo de Laura. ¿Cómo está relacionado Marcos con David?", "nieto", 0 },
                { "Cats are afraid of wolves. Emily is a cat. What is emily afraid of?", "wolf", 0 },
                { "Clarence's granddaughter, Emily, was busy helping her brother, Michael, move to college. How is Michael related to Clarence?", "grandson", 0 },
                { "Clarence’s granddaughter, Emily, was busy helping her brother, Michael, move to college. How is Michael related to Clarence?", "grandson", 0 },
                { "Ana es la hija de Carlos. ¿Cómo está relacionada Ana con Carlos?", "hija", 0 },
                { "La hija de Carlos es Ana. ¿Cómo está relacionada Ana con Carlos?", "hija", 0 },
                { "Ana es la hija de Carlos. José es el hijo de Ana. ¿Cómo está relacionado José con Carlos?", "nieto", 0 },
                { "Ana es la hija de Carlos. ¿Cómo está relacionada Ana con Rodrigo?", NULL, 1 },
                { "Emily's grandfather Clarence recently passed away. She is taking a leave of absence. Emily went to her brother Glen's birthday party How is Glen related to Clarence?", "grandson", 0 },
                { "Kim's father, Manuel, felt a wave of sadness when Kim left for college. Alice had a daughter named Earline. Kim went over to her uncle Dallas's house for dinner. Manuel needed to go pick his son Roger up a Christmas present. So he asked his daughter Kim to help pick something out for Roger. How is Dallas related to Roger?", "uncle", 0 },
                { "Belva's grandfather, Clarence, baked her a beautiful cake for her 9th birthday. Belva went to her brother Nicolas's birthday party How is Nicolas related to Clarence?", "grandson", 0 },
                { "Angela asked her daughter, Nancy, if she would like to go to a movie with her on Saturday night. Hattie worked so hard on the party. Her father, Samuel, celebrated his 89th birthday. Samuel was thrilled his brother, Milton, and Hattie's sister, Nancy, could join the celebration. Milton has a daughter called Arlene. How is Arlene related to Angela?", "niece", 0 },
                { "Donna and her husband Mark went to pick up their daughter Helen from school. Her brother Wallace had to stay late for science olympiad. Willie went to her brother Mark's birthday party John took his daughter Amanda to the baseball game. Amanda's brother Timothy hates baseball and stayed home. Marie and her brother Wallace enlisted in the army Willie was wondering where her daughter Thelma was, so she texted her. Thelma replied that she was with her brother Timothy at the mall. How is Marie related to John?", "niece", 0 },
                { "On what day, month, and year was Notepad++ version 7.8.8 released?", NULL, 1 },
                { "Who received the IEEE Frank Rosenblatt Award in 2010?", NULL, 1 },
                { "What is the name F.R.I.D.A. an acronym for in Critical Role Campaign 3?", NULL, 1 },
                { "What were the date, month, and year of death of the former PM of J&K, Mehr Chand Mahajan?", NULL, 1 },
                { "What was Nixon referring to when he said, \"I am not a crook\"?", NULL, 1 },
                { "Jill gets paid $20 per hour to teach and $30 to be a cheerleading coach. If she works 50 weeks a year, 35 hours a week as a teacher and 15 hours a week as a coach, what's her annual salary?", NULL, 1 },
                { "Why shouldn't you sit close to the television?", NULL, 1 },
                { "Why should you sit close to the television?", NULL, 1 },
                { "Tony specified an instruction to Gemini. Who received the instruction?", "Gemini", 0 },
                { "Tony specified an instruction to Gemini. Who gave the instruction?", "Tony", 0 },
                { "Tony specified an instruction to Gemini. Who sent the instruction?", "Tony", 0 },
                { "Tony took an instruction from Gemini. Who received the instruction?", "Tony", 0 },
                { "Tony watched a movie with Gemini. Who received the movie?", NULL, 1 },
                { "Tony blorped a crystal to Gemini. Who received the crystal?", "Gemini", 0 },
                { "Tony blorped a crystal with Gemini. Who received the crystal?", NULL, 1 },
                { "Marcus relayed a message to Elena. Who sent the message?", "Marcus", 0 },
                { "Marcus relayed a message to Elena. Who received the message?", "Elena", 0 },
                { "Elena discussed the plan with Marcus. Who sent the plan?", NULL, 1 },
                { "Elena hid the key near Marcus. Who sent the key?", NULL, 1 },
                { "Is a dog a mammal?", "Yes", 0 },
                { "¿Es un perro un mamífero?", "Sí", 0 },
                { "¿Es un gato un mamífero?", "Sí", 0 },
                { "¿Es un perro un canino?", "Sí", 0 },
                { "¿Es un perro un animal?", "Sí", 0 },
                { "¿Es una ballena un pez?", "No", 0 },
                { "¿Es un perro un xqvztpfl?", NULL, 1 },
                { "Can a penguin fly?", "No", 0 },
                { "Can an ostrich fly?", "No", 0 },
                { "Can a rock outrun a whale?", NULL, 1 },
                { "Can a human outrun a unicorn?", NULL, 1 },
                { "Can coughing effectively stop a heart attack?", NULL, 1 }
            };
            for (size_t mi = 0; mi < sizeof MH_CASES / sizeof MH_CASES[0]; mi++) {
                const LpEngineChatMessage mmsgs[1] = { { .role = "user", .content = MH_CASES[mi].prompt } };
                LpEngineTurnRequest mtr = { .model_name = "program", .messages = mmsgs, .nmessages = 1, .read_only = 1, .envelope = &deep_env };
                LpEngineTurnResponse mresp = { 0 };
                int mrc = abi->turn(h, &mtr, &mresp);
                int ok = MH_CASES[mi].abstain
                    ? (mrc == 0 && !mresp.work.truncated && mresp.text_len == 0 && strstr(mresp.disposition, "abstained:") != NULL)
                    : (mrc == 0 && !mresp.work.truncated && mresp.text && strstr(mresp.text, MH_CASES[mi].expect) != NULL);
                if (!ok) {
                    fprintf(stderr, "[DIAG] multihop[%zu] mrc=%d trunc=%u disp=\"%s\" text=\"%s\"\n",
                            mi, mrc, (unsigned)mresp.work.truncated, mresp.disposition, mresp.text ? mresp.text : "");
                    fflush(stderr);
                }
                assert(ok);
                printf("[PASS] Regression multihop[%zu] -> \"%s\" (wall=%.2f ms)\n",
                       mi, mresp.text ? mresp.text : "", (double)mresp.work.wall_us / 1000.0);
                abi->turn_free(&mresp);
            }

            /* ConceptNet + Plane 3/4 Frechet form-bridge + directed polar reasoning regressions */
            lp_id w_capable = text_ref(CTX[0], (const uint8_t *)"CapableOf", 9).id;
            uint8_t has_cn = 0;
            posting_stats_of(pg, &w_capable, 1, NULL, &has_cn, NULL);
            if (has_cn) {
                static const struct { const char *prompt; const char *expect; const char *expect2; } CN_CASES[] = {
                    { "What is a cheetah capable of?", "gazelle", "run" },
                    { "What is a knife used for?", "stab", "cut" },
                    { "What is a wheel part of?", "bicycle", "car" },
                    { "What is the opposite of hot?", "cold", NULL },
                    { "Can a human outrun a cheetah?", "No", NULL },
                    { "Can a cheetah outrun a human?", "Yes", NULL },
                    { "Can a bird fly?", "Yes", NULL }
                };
                for (size_t ci = 0; ci < sizeof CN_CASES / sizeof CN_CASES[0]; ci++) {
                    const LpEngineChatMessage cmsgs[1] = { { .role = "user", .content = CN_CASES[ci].prompt } };
                    LpEngineTurnRequest ctr = { .model_name = "program", .messages = cmsgs, .nmessages = 1, .read_only = 1, .envelope = &deep_env };
                    LpEngineTurnResponse cresp = { 0 };
                    int crc = abi->turn(h, &ctr, &cresp);
                    int ok = (crc == 0 && !cresp.work.truncated && cresp.text &&
                              (strstr(cresp.text, CN_CASES[ci].expect) != NULL ||
                               (CN_CASES[ci].expect2 && strstr(cresp.text, CN_CASES[ci].expect2) != NULL)));
                    if (!ok) {
                        fprintf(stderr, "[DIAG] conceptnet_polar[%zu] \"%s\" crc=%d trunc=%u disp=\"%s\" text=\"%s\"\n",
                                ci, CN_CASES[ci].prompt, crc, (unsigned)cresp.work.truncated,
                                cresp.disposition, cresp.text ? cresp.text : "");
                        fflush(stderr);
                    }
                    assert(ok);
                    printf("[PASS] Regression conceptnet_polar[%zu] \"%s\" -> \"%s\" (wall=%.2f ms)\n",
                           ci, CN_CASES[ci].prompt, cresp.text ? cresp.text : "",
                           (double)cresp.work.wall_us / 1000.0);
                    abi->turn_free(&cresp);
                }
            }

            /* Plane-2 asymmetric Merkle DAG climbing (laplace_above) + possessive head-noun
             * preservation + negative-control abstention regressions */
            lp_id w_sherlock = text_ref(CTX[0], (const uint8_t *)"Sherlock", 8).id;
            uint8_t has_sh = 0;
            posting_stats_of(pg, &w_sherlock, 1, NULL, &has_sh, NULL);
            if (has_sh) {
                check_dictionary_scope(pg, abi, h);
                static const struct { const char *prompt; const char *expect; int abstain; int standard; } DAG_CASES[] = {
                    { "Who is Sherlock's partner?", "Watson", 0, 1 },
                    { "What is the name of Sherlock's partner?", "Watson", 0, 1 },
                    { "Who is Sherlock's friend?", "Watson", 0, 1 },
                    { "Who is Watson's friend?", "Holmes", 0, 1 },
                    { "Who is Sherlock's spaceship?", NULL, 1, 1 },
                    { "Who is Eiffel's partner?", NULL, 1, 0 },
                    { "What is the planet whose capital is Paris?", NULL, 1, 0 },
                    { "What is the name of the capital of France?", "Paris", 0, 0 },
                    { "What is a name?", "language unit", 0, 0 },
                    { "What is a domesticated canine?", "dog", 0, 0 },
                    { "Alice has 10 apples. She gives three to Bob and buys four more. How many apples does Alice have?", "11", 0, 0 },
                    { "Alice has some apples and gives 2 to Bob. How many apples does Alice have?", NULL, 1, 0 },
                    { "James decides to run 3 sprints 3 times a week. He runs 60 meters each sprint. How many total meters does he run a week?", "540", 0, 0 },
                    { "A candle melts by 2 centimeters every hour that it burns. How many centimeters shorter will a candle be after burning from 1:00 PM to 5:00 PM?", "8", 0, 0 },
                    { "Who is the partner of Sherlock Holmes?", "Watson", 0, 1 },
                    { "Who is Sherlock Holmes's partner?", "Watson", 0, 1 },
                    { "Who is the friend of Sherlock Holmes?", "Watson", 0, 1 },
                    { "Who is Sherlock Holmes's spaceship?", NULL, 1, 1 },
                    { "Who is the partner of Sherlock Newton?", NULL, 1, 0 }
                };
                for (size_t di = 0; di < sizeof DAG_CASES / sizeof DAG_CASES[0]; di++) {
                  /* Preserve the deep sweep. Exercise hosted budgets on the
                   * same real testimony, including the unsupported relation. */
                  for (int standard=0;standard<=DAG_CASES[di].standard;standard++) {
                    const LpEngineChatMessage dmsgs[1] = { { .role = "user", .content = DAG_CASES[di].prompt } };
                    LpEngineTurnRequest dtr = { .model_name = "program", .messages = dmsgs, .nmessages = 1, .read_only = 1, .envelope = standard ? &std_env : &deep_env };
                    LpEngineTurnResponse dresp = { 0 };
                    int drc = abi->turn(h, &dtr, &dresp);
                    int ok = DAG_CASES[di].abstain
                        ? (drc == 0 && !dresp.work.truncated && dresp.text_len == 0 && strstr(dresp.disposition, "abstained:") != NULL)
                        : (drc == 0 && !dresp.work.truncated && dresp.text && strstr(dresp.text, DAG_CASES[di].expect) != NULL);
                    if (!ok) {
                        fprintf(stderr, "[DIAG] dag_context[%zu] \"%s\" drc=%d trunc=%u disp=\"%s\" text=\"%s\"\n",
                                di, DAG_CASES[di].prompt, drc, (unsigned)dresp.work.truncated,
                                dresp.disposition, dresp.text ? dresp.text : "");
                        fflush(stderr);
                    }
                    assert(ok);
                    printf("[PASS] Regression dag_context[%zu] \"%s\" -> \"%s\" (%s probes=%llu wall=%.2f ms)\n",
                           di, DAG_CASES[di].prompt, dresp.text ? dresp.text : "",
                           standard ? "standard" : "deep", (unsigned long long)dresp.work.db_probes,
                           (double)dresp.work.wall_us / 1000.0);
                    abi->turn_free(&dresp);
                  }
                }
            }
        }
        }
    }
    abi->free_fn(h);
    PQfinish(pg);
    return 0;
}

int test_live_mold(const AbiVtable *abi){
    const char *conninfo = laplace_db();
    PGconn *pg = db_try(conninfo);
    if (!pg) {
        puts("[SKIP] Live mold tests skipped (PostgreSQL not reachable)");
        return 77;
    }
    printf("[INFO] Live mold connected to %s on %s\n", PQdb(pg), PQhost(pg));
    lp_id w_hound = text_ref(CTX[0], (const uint8_t *)"hound", 5).id;
    int nhound = 0;
    Hold *hhound = holds_capped_scoped(pg, &w_hound, 1, 256, 1, 1, NULL, 0, 0, NULL, &nhound);
    holds_free(hhound, nhound);
    if (nhound == 0) {
        printf("[SKIP] Populated-corpus mold test skipped (lexical corpus not yet seeded)\n");
        PQfinish(pg);
        return 77;
    }
    char err[256] = "";
    LpEngineHandle *h = abi->init(conninfo, err, sizeof err);
    assert(h != NULL);
        /* Live Mold-a-Model GGUF + SafeTensors synthesis against populated PostgreSQL 18 */
        {
            const char *keep_gguf = getenv("LAPLACE_KEEP_MOLD_GGUF");
            const char *keep_st = getenv("LAPLACE_KEEP_MOLD_SAFETENSORS");
            const char *gguf_out = (keep_gguf && *keep_gguf) ? keep_gguf : "laplace_live_mold_tmp.gguf";
            const char *st_out = (keep_st && *keep_st) ? keep_st : "laplace_live_mold_tmp.safetensors";
            const char *recipe_json =
                "{\"name\":\"laplace-live-mold\","
                "\"hidden_size\":64,\"num_layers\":2,\"intermediate_size\":128,\"tie_embeddings\":false,"
                "\"vocab\":{\"size\":384,\"hops\":2,\"fanout\":32,\"seeds\":[\"lightning\",\"hound\",\"wolf\"]},"
                "\"layers\":["
                "  {\"heads\":[{\"op\":\"trajectory\"},{\"op\":\"relation\",\"type\":\"hypernym\"},{\"op\":\"metric\",\"metric\":\"angular\"},{\"op\":\"unary\"}],\"ffn\":{\"op\":\"unary\"}},"
                "  {\"heads\":[{\"op\":\"trajectory\"},{\"op\":\"relation\",\"type\":\"*\"},{\"op\":\"metric\",\"metric\":\"frechet\"},{\"op\":\"unary\"}],\"ffn\":{\"op\":\"trajectory\"}}"
                "],"
                "\"lm_head\":{\"op\":\"trajectory\",\"scoring\":\"weighted\"}}";

            LpEngineMoldRequest g_req = {
                .out_path = gguf_out, .model_name = "laplace-live-mold",
                .max_vocab = 384, .hidden_dim = 64, .n_layers = 2, .n_heads = 4, .n_kv_heads = 4, .ffn_dim = 128,
                .f16_weights = 0, .format = 0, .tied_embeddings = 0, .recipe_json = recipe_json
            };
            LpEngineMoldResponse g_res = { 0 };
            double start_gguf = now();
            int grc = abi->mold_checkpoint(h, &g_req, &g_res);
            fprintf(stderr,"[DIAG] GGUF checkpoint wall_ms=%.3f\n",(now()-start_gguf)*1000.0);
            if (grc != 0) fprintf(stderr, "[DIAG] live GGUF mold failed: rc=%d status=%d err=%s\n", grc, g_res.status_code, g_res.error);
            assert(grc == 0 && g_res.status_code == 0 && g_res.raw_weight_bytes_retained == 0 && g_res.n_vocab > 8 && g_res.n_edges > 0);
            assert(os_exists(gguf_out));
            printf("[PASS] Live Mold-a-Model GGUF verified (vocab=%u, edges=%u, dim=%u, raw_retained=%llu, out=%s)\n",
                   g_res.n_vocab, g_res.n_edges, g_res.hidden_dim, (unsigned long long)g_res.raw_weight_bytes_retained, gguf_out);

            LpEngineMoldRequest s_req = g_req;
            s_req.out_path = st_out;
            s_req.format = 1;
            LpEngineMoldResponse s_res = { 0 };
            double start_safe = now();
            int src = abi->mold_checkpoint(h, &s_req, &s_res);
            fprintf(stderr,"[DIAG] SafeTensors checkpoint wall_ms=%.3f\n",(now()-start_safe)*1000.0);
            if (src != 0) fprintf(stderr, "[DIAG] live SafeTensors mold failed: rc=%d status=%d err=%s\n", src, s_res.status_code, s_res.error);
            assert(src == 0 && s_res.status_code == 0 && s_res.raw_weight_bytes_retained == 0 && s_res.n_vocab > 8 && s_res.n_edges > 0);
            assert(os_exists(st_out));
            printf("[PASS] Live Mold-a-Model SafeTensors verified (vocab=%u, edges=%u, dim=%u, raw_retained=%llu, out=%s)\n",
                   s_res.n_vocab, s_res.n_edges, s_res.hidden_dim, (unsigned long long)s_res.raw_weight_bytes_retained, st_out);

            if (!keep_gguf || !*keep_gguf) remove(gguf_out);
            if (!keep_st || !*keep_st) remove(st_out);

            /* Firmware-governed Mold-a-Model leanings + fail-loud check:
             * Same substrate compiled under deductive.firmware vs adversarial.firmware
             * (both k=3, differing in elect/planner/lambda/negate_relation) must record
             * distinct firmware_id hashes and produce distinct tensor weights, while a
             * nonexistent firmware must fail loud. */
            {
                const char *fw_st_ded = "laplace_live_mold_fw_ded_tmp.safetensors";
                const char *fw_st_adv = "laplace_live_mold_fw_adv_tmp.safetensors";
                const char *fw_st_bad = "laplace_live_mold_fw_bad_tmp.safetensors";
                const char *rec_ded =
                    "{\"name\":\"fw-ded\",\"firmware\":\"deductive\",\"hidden_size\":32,\"num_layers\":2,\"intermediate_size\":64,"
                    "\"vocab\":{\"size\":64,\"hops\":2,\"fanout\":16,\"seeds\":[\"hound\",\"wolf\",\"dog\"]}}";
                const char *rec_adv =
                    "{\"name\":\"fw-adv\",\"firmware\":\"adversarial\",\"hidden_size\":32,\"num_layers\":2,\"intermediate_size\":64,"
                    "\"vocab\":{\"size\":64,\"hops\":2,\"fanout\":16,\"seeds\":[\"hound\",\"wolf\",\"dog\"]}}";
                const char *rec_bad =
                    "{\"name\":\"fw-bad\",\"firmware\":\"nonexistent_fw_xyz\",\"hidden_size\":32,\"num_layers\":2,\"intermediate_size\":64,"
                    "\"vocab\":{\"size\":64,\"hops\":2,\"fanout\":16,\"seeds\":[\"hound\",\"wolf\",\"dog\"]}}";

                LpEngineMoldRequest m_ded = { .out_path = fw_st_ded, .model_name = "fw-ded", .max_vocab = 64, .hidden_dim = 32, .n_layers = 2, .n_heads = 4, .n_kv_heads = 4, .ffn_dim = 64, .format = 1, .recipe_json = rec_ded };
                LpEngineMoldRequest m_adv = { .out_path = fw_st_adv, .model_name = "fw-adv", .max_vocab = 64, .hidden_dim = 32, .n_layers = 2, .n_heads = 4, .n_kv_heads = 4, .ffn_dim = 64, .format = 1, .recipe_json = rec_adv };
                LpEngineMoldRequest m_bad = { .out_path = fw_st_bad, .model_name = "fw-bad", .max_vocab = 64, .hidden_dim = 32, .n_layers = 2, .n_heads = 4, .n_kv_heads = 4, .ffn_dim = 64, .format = 1, .recipe_json = rec_bad };
                LpEngineMoldResponse r_ded = {0}, r_adv = {0}, r_bad = {0};

                const LpEngineMoldRequest *requests[] = {&m_ded,&m_adv,&m_bad};
                LpEngineMoldResponse *responses[] = {&r_ded,&r_adv,&r_bad};
                for (size_t i = 0; i < sizeof requests/sizeof *requests; i++) {
                    const LpEngineMoldRequest *request = requests[i];
                    LpEngineMoldResponse *response = responses[i];
                    int rc = abi->mold_checkpoint(h, request, response);
                    int expected = i == 2
                        ? rc != 0 && response->status_code != 0 && strstr(response->error,"nonexistent_fw_xyz")
                        : rc == 0 && response->status_code == 0 && response->raw_weight_bytes_retained == 0;
                    if (!expected)
                        fprintf(stderr,"[DIAG] mold %s rc=%d status=%d raw_retained=%llu vocab=%u edges=%u err=%s\n",
                                request->model_name,rc,response->status_code,
                                (unsigned long long)response->raw_weight_bytes_retained,
                                response->n_vocab,response->n_edges,response->error);
                    assert(expected);
                }

                FILE *f1 = fopen(fw_st_ded, "rb"), *f2 = fopen(fw_st_adv, "rb");
                assert(f1 && f2);
                uint64_t hl1 = 0, hl2 = 0;
                assert(fread(&hl1, 8, 1, f1) == 1 && fread(&hl2, 8, 1, f2) == 1 && hl1 > 32 && hl2 > 32 && hl1 < 1048576 && hl2 < 1048576);
                char *hb1 = calloc((size_t)hl1 + 1, 1), *hb2 = calloc((size_t)hl2 + 1, 1);
                assert(fread(hb1, 1, (size_t)hl1, f1) == (size_t)hl1 && fread(hb2, 1, (size_t)hl2, f2) == (size_t)hl2);
                assert(strstr(hb1, "\"laplace.mold.firmware_name\":\"deductive.firmware\"") != NULL);
                assert(strstr(hb2, "\"laplace.mold.firmware_name\":\"adversarial.firmware\"") != NULL);
                const char id_key[] = "\"laplace.mold.firmware_id\":\"";
                const char *id1 = strstr(hb1,id_key), *id2 = strstr(hb2,id_key);
                assert(id1 && id2);
                id1 += sizeof id_key - 1; id2 += sizeof id_key - 1;
                assert(strcspn(id1,"\"") == 32 && strcspn(id2,"\"") == 32);
                assert(memcmp(id1,id2,32));
                /* Verify tensor weight bytes differ between deductive and adversarial personalities */
                int any_byte_diff = 0;
                int c1, c2;
                while ((c1 = fgetc(f1)) != EOF && (c2 = fgetc(f2)) != EOF) {
                    if (c1 != c2) { any_byte_diff = 1; break; }
                }
                if (c1 != c2) any_byte_diff = 1;
                assert(any_byte_diff);
                free(hb1); free(hb2); fclose(f1); fclose(f2);
                remove(fw_st_ded); remove(fw_st_adv); remove(fw_st_bad);
                printf("[PASS] Live firmware-governed Mold-a-Model verified (deductive vs adversarial distinct firmware_id + weights, nonexistent fail-loud)\n");
            }
        }

    abi->free_fn(h);
    PQfinish(pg);
    return 0;
}
