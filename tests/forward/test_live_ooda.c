#include "test_common.h"

int test_live_ooda(void){
    const char *conninfo = laplace_db();
    PGconn *pg = db_try(conninfo);
    if (!pg) {
        puts("[SKIP] Live OODA tests skipped (PostgreSQL not reachable)");
        return 77;
    }
    printf("[INFO] Live OODA connected to %s on %s\n", PQdb(pg), PQhost(pg));
    static const char *const CLEAN_NAMES[2] = { "test-2c-icx", "ooda-monologue" };
    test_cleanup_witnesses(pg, CLEAN_NAMES, 2);

    /* Closed-loop OODA icx self-repair against live DB */
    {
        const char *tmp_c = "laplace_ooda_repair_tmp.c";
        FILE *cf = fopen(tmp_c, "wb");
        assert(cf != NULL);
        const char *broken = "int broken_fn(void) { int x = 7 return x; }\n";
        fwrite(broken, 1, strlen(broken), cf);
        fclose(cf);

        char icx_exe[1024] = "", icx_check_cmd[1152];
        int has_icx = test_resolve_exe("icx.exe", icx_exe, sizeof icx_exe) || test_resolve_exe("icx", icx_exe, sizeof icx_exe);
        snprintf(icx_check_cmd, sizeof icx_check_cmd, "\"%s\" -fsyntax-only %s", has_icx ? icx_exe : "icx", tmp_c);
        char *probe_argv[] = { has_icx ? icx_exe : "icx", "--version", NULL };
        char *pout = NULL; int pcode = 127;
        if (has_icx && os_run_captured(probe_argv, 10, 4096, &pout, &pcode) && pcode == 0) {
            char errf[256] = "";
            Firmware cfw = { 0 };
            char cfwp[4300];
            snprintf(cfwp, sizeof cfwp, "%s/../firmware/coding.firmware", laplace_recipes());
            assert(firmware_load_checked(cfwp, FW_PULL, &cfw, errf, sizeof errf) == 0);

            LpOodaRequest oreq = {
                .conninfo = conninfo, .pg = pg, .fw = &cfw,
                .code_path = tmp_c, .lang = "c",
                .verify_cmd = icx_check_cmd,
                .witness_name = "test-2c-icx",
                .max_rounds = 3, .write_file = 1, .read_only = 0
            };
            LpOodaResult ores = { 0 };
            int orc = lp_ooda_run(&oreq, &ores);
            assert(orc == 0 && ores.verified == 1 && ores.rounds_run >= 2);
            assert(!lp_id_eq(&ores.source_id, &ores.patched_id));
            assert(ores.patched_code && strstr(ores.patched_code, "7;") != NULL);
            lp_ooda_result_free(&ores);
            printf("[PASS] Closed-loop OODA icx compile-fail -> self-repair + WIN witness verified\n");

            /* AST scope symbol-table typo repair (zero log-scraping) */
            const char *typo_c = "laplace_ooda_scope_tmp.c";
            FILE *sf = fopen(typo_c, "wb");
            assert(sf != NULL);
            const char *broken_scope = "int sum_fn(int count) { return cont + 1; }\n";
            fwrite(broken_scope, 1, strlen(broken_scope), sf);
            fclose(sf);

            char icx_scope_cmd[1152];
            snprintf(icx_scope_cmd, sizeof icx_scope_cmd, "\"%s\" -fsyntax-only %s", has_icx ? icx_exe : "icx", typo_c);
            LpOodaRequest sreq = {
                .conninfo = conninfo, .pg = pg, .fw = &cfw,
                .code_path = typo_c, .lang = "c",
                .verify_cmd = icx_scope_cmd,
                .witness_name = "test-2c-icx",
                .max_rounds = 3, .write_file = 1, .read_only = 0
            };
            LpOodaResult sres = { 0 };
            int src_rc = lp_ooda_run(&sreq, &sres);
            assert(src_rc == 0 && sres.verified == 1 && sres.rounds_run >= 2);
            assert(sres.patched_code && strstr(sres.patched_code, "return count + 1") != NULL);
            lp_ooda_result_free(&sres);
            remove(typo_c);
            printf("[PASS] Closed-loop OODA AST scope symbol-table repair verified\n");

            /* Explicit WHY_NOT residual on unrepairable error */
            const char *bad_c = "laplace_ooda_whynot_tmp.c";
            FILE *bf = fopen(bad_c, "wb");
            assert(bf != NULL);
            const char *unfixable = "int bad_fn(void) { unknown_symbol_xyz(1, 2, 3); }\n";
            fwrite(unfixable, 1, strlen(unfixable), bf);
            fclose(bf);

            char icx_bad_cmd[1152];
            snprintf(icx_bad_cmd, sizeof icx_bad_cmd, "\"%s\" -fsyntax-only %s", has_icx ? icx_exe : "icx", bad_c);
            LpOodaRequest breq = {
                .conninfo = conninfo, .pg = pg, .fw = &cfw,
                .code_path = bad_c, .lang = "c",
                .verify_cmd = icx_bad_cmd,
                .witness_name = "test-2c-icx",
                .max_rounds = 2, .write_file = 1, .read_only = 0
            };
            LpOodaResult bres = { 0 };
            int brc = lp_ooda_run(&breq, &bres);
            assert(brc != 0 && bres.verified == 0 && strstr(bres.disposition, "WHY_NOT:") != NULL);
            lp_ooda_result_free(&bres);
            remove(bad_c);
            printf("[PASS] Closed-loop OODA explicit WHY_NOT residual verified\n");

            /* Live substrate AST workspace-code header discovery (#include "engine_abi.h") */
            {
                const char *sub_c = "laplace_ooda_sub_ast_tmp.c";
                FILE *asf = fopen(sub_c, "wb");
                assert(asf != NULL);
                const char *need_hdr = "void *probe_fn(void) { LpEngineHandle *h = lp_engine_init(0, 0, 0); return h; }\n";
                fwrite(need_hdr, 1, strlen(need_hdr), asf);
                fclose(asf);

                char inc_fwd[4300], inc_nat[4300], icx_sub_cmd[8800];
                snprintf(inc_fwd, sizeof inc_fwd, "%s/../src/forward", laplace_recipes());
                snprintf(inc_nat, sizeof inc_nat, "%s/../../Laplace-Native/include", laplace_recipes());
                os_slashes(inc_fwd); os_slashes(inc_nat);
                snprintf(icx_sub_cmd, sizeof icx_sub_cmd, "\"%s\" -fsyntax-only \"-I%s\" \"-I%s\" %s",
                         has_icx ? icx_exe : "icx", inc_fwd, inc_nat, sub_c);

                LpOodaRequest areq = {
                    .conninfo = conninfo, .pg = pg, .fw = &cfw,
                    .code_path = sub_c, .lang = "c",
                    .verify_cmd = icx_sub_cmd,
                    .witness_name = "test-2c-icx",
                    .max_rounds = 3, .write_file = 0, .read_only = 1
                };
                LpOodaResult ares = { 0 };
                int arc = lp_ooda_run(&areq, &ares);
                if (arc == 0 && ares.verified == 1 && ares.patched_code && strstr(ares.patched_code, "engine_abi.h") != NULL) {
                    printf("[PASS] Closed-loop OODA live workspace-code AST header discovery (#include \"engine_abi.h\") verified\n");
                } else {
                    /* Fail loud if workspace-code was ingested (LpEngineHandle exists in substrate) */
                    lp_id sym = text_ref(CTX[0], (const uint8_t *)"LpEngineHandle", 14).id;
                    int nh = 0;
                    Hold *hh = holds_capped_scoped(pg, &sym, 1, 8, 1, 3, NULL, 0, 0, NULL, &nh);
                    holds_free(hh, nh);
                    if (nh > 0) {
                        fprintf(stderr, "[FAIL] workspace-code present (nh=%d) but OODA AST header repair failed: arc=%d verified=%d disp=%s\n",
                                nh, arc, ares.verified, ares.disposition);
                        assert(arc == 0 && ares.verified == 1);
                    } else {
                        printf("[SKIP] OODA workspace-code AST header discovery skipped (workspace-code not ingested)\n");
                    }
                }
                lp_ooda_result_free(&ares);
                remove(sub_c);
            }
        }
        free(pout);
        remove(tmp_c);
    }


    test_cleanup_witnesses(pg, CLEAN_NAMES, 2);
    PQfinish(pg);
    return 0;
}
