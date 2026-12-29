#include "forward/test_common.h"

static int run_offline_suite(const AbiVtable *abi){
    test_firmware_suite();
    test_forward_unicode_and_multiclause();
    test_astar_heuristic();
    test_witness_attribution();
    test_chess_search_offline();
    test_ooda_ast_offline();
    test_contrast();
    test_standardization_offline();
    test_abi_dll_offline(abi);
    return 0;
}

/* Use two recorded identifiers with distinct signed loss. A closed
 * scope removes testimony while preserving the measured geometry. */
static int read_ooda_curves(const char *db, char **words){
    PGconn *pg = db_read(db);
    Ref a = text_ref(CTX[0], (const uint8_t *)words[0], strlen(words[0]));
    Ref b = text_ref(CTX[0], (const uint8_t *)words[1], strlen(words[1]));
    Ref vertices[] = {a,b,a, a,b,a, b,b,a};
    lp_id ids[] = {a.id,b.id};
    int n = 0;
    LpSalienceRow *rows = salience_of(pg,ids,2,NULL,0,&n);
    assert(rows && n == 2 && rows[0].df && rows[1].df);
    double change = (rows[1].loss_contrast - rows[0].loss_contrast) / 3.0;
    assert(change != 0);
    free(rows);
    LpOodaRequest req = {.pg=pg,.read_only=1,.receipt_out=stdout};
    LpOodaCurve curves[] = {{.count=3}, {.start=3,.count=3}, {.start=6,.count=3}};
    size_t pick;
    assert(lp_ooda_rank_curves(pg,&req,vertices,9,curves,3,&pick) == 0);
    assert(fabs(curves[2].loss_change-change) < 1e-14 && pick == (change < 0 ? 2u : 1u));
    double distance = curves[2].frechet;
    assert(distance > 0 && curves[2].edits == 1);
    req.witness_scoped = 1;
    assert(lp_ooda_rank_curves(pg,&req,vertices,9,curves,3,&pick) == 0);
    assert(pick == 1 && curves[2].loss_change == 0 && curves[2].frechet == distance);
    PQfinish(pg);
    return 0;
}

int main(int argc, char **argv){
    if(argc==2 && !strcmp(argv[1],"--contrast")){ test_contrast(); return 0; }
    int ooda_curves     = argc == 5 && !strcmp(argv[1], "--read-ooda-curves");
    int curves          = argc == 5 && !strcmp(argv[1], "--read-curves");
    int cancel          = argc >= 4 && !strcmp(argv[1], "--read-cancel");
    int languages       = argc == 7 && !strcmp(argv[1], "--read-languages");
    int abi_args        = argc == 2 || (argc == 3 && *argv[2]);
    int export_scope    = abi_args && !strcmp(argv[1], "--export-scope");
    int offline         = argc == 2 && !strcmp(argv[1], "--offline");
    int chess_only      = argc == 2 && (!strcmp(argv[1], "--chess-only") || !strcmp(argv[1], "--live-chess"));
    int policy_only     = argc == 2 && !strcmp(argv[1], "--predicate-policy");
    int live_envelopes  = argc == 2 && !strcmp(argv[1], "--live-envelopes");
    int live_ooda       = argc == 2 && !strcmp(argv[1], "--live-ooda");
    int live_attribution = argc == 2 && !strcmp(argv[1], "--live-attribution");
    int live_regress    = abi_args && !strcmp(argv[1], "--live-regressions");
    int live_mold       = abi_args && !strcmp(argv[1], "--live-mold");
    int read_standard   = (argc == 5 || argc == 6) && !strcmp(argv[1], "--abi-read");
    int read_unlimited  = (argc == 5 || argc == 6) && !strcmp(argv[1], "--abi-read-unlimited");
    int long_history    = argc == 6 && !strcmp(argv[1], "--abi-read-history-unlimited");
    int read_history    = long_history || (argc == 6 && !strcmp(argv[1], "--abi-read-history"));
    int dialogue        = argc >= 6 && !strcmp(argv[1], "--abi-dialogue");

    /* A malformed read command must never fall through into fixture writes. */
    if (argc > 1 && !cancel && !ooda_curves && !curves && !languages && !export_scope && !offline && !chess_only && !policy_only &&
        !live_envelopes && !live_ooda && !live_attribution && !live_regress && !live_mold &&
        !read_standard && !read_unlimited && !read_history && !dialogue) {
        fputs("Expected --read-cancel db word [word ...], --read-ooda-curves db first second, --read-curves db first second, --read-languages db word present present absent, "
              "--offline, --export-scope [library], --predicate-policy, --chess-only, --live-envelopes, --live-ooda, "
              "--live-attribution, --live-chess, --live-regressions [library], --live-mold [library], --abi-read[-unlimited] library session prompt [witness] "
              "or --abi-read-history[-unlimited] library session prompt history\n", stderr);
        return 2;
    }

    setvbuf(stdout, NULL, _IONBF, 0);
    db_conninfo_default(LAPLACE_CONNINFO_DEFAULT);
    tier0_open(NULL);
    table_init();
    ctx_open(1);

    if (ooda_curves) return read_ooda_curves(argv[2], argv+3);
    if (curves) return test_live_curves(argv[2], argv + 3);
    if (cancel) return test_live_cancel(argv[2], argv+3, argc-3);
    if (languages) return test_live_languages(argv[2], argv[3], argv + 4);
    if (dialogue) {
        lp_id *scope = lp_alloc((size_t)argc * sizeof *scope);
        LpEngineChatMessage *items = lp_alloc((size_t)argc * sizeof *items);
        int i = 3, n = 0, nw = 0, rc = 2;
        for (; i < argc && strcmp(argv[i], "--"); i++) {
            if (strlen(argv[i]) != 32 || !lp_id_unhex(argv[i], &scope[nw++])) goto done;
        }
        if (++i >= argc || (argc - i) % 2) goto done;
        for (; i < argc; i += 2) items[n++] = (LpEngineChatMessage){ argv[i], argv[i + 1] };
        if (strcmp(items[n - 1].role, "user")) goto done;
        rc = test_abi_read(argv[2], "stateless", NULL, LP_ENVELOPE_UNLIMITED, nw ? scope : NULL, nw, NULL, items, (uint32_t)n);
done:
        lp_free(items); lp_free(scope);
        return rc;
    }
    if (read_standard || read_unlimited || read_history) {
        lp_id id;
        int scoped = !read_history && argc == 6;
        if (scoped && (strlen(argv[5]) != 32 || !lp_id_unhex(argv[5], &id))) return 2;
        return test_abi_read(argv[2], argv[3], argv[4], (read_unlimited || long_history) ? LP_ENVELOPE_UNLIMITED : LP_ENVELOPE_STANDARD,
                             scoped ? &id : NULL, scoped, read_history ? argv[5] : NULL, NULL, 0);
    }
    if (policy_only) {
        test_occurrence_sets();
        test_predicate_policy();
        test_publication_masks();
        return 0;
    }
    if (live_ooda) return test_live_ooda();
    if (live_attribution) return test_live_attribution();
    if (chess_only) return test_live_chess();

    const char *library = (live_regress || live_mold || export_scope) && argc == 3 ? argv[2] : LAPLACE_ENGINE_ABI_DLL;
    if (live_regress || live_mold || export_scope) {
        fprintf(stderr,"[INFO] Live test library %s\n", library);
        fprintf(stderr,"[INFO] Live regression firmware %s\n", firmware_path());
    }
    AbiVtable abi = test_load_abi_dll(library);
    if (export_scope) return test_abi_export_scope(&abi);
    if (offline) return run_offline_suite(&abi);
    if (live_envelopes) return test_live_envelopes(&abi);
    if (live_regress) return test_live_regressions(&abi);
    if (live_mold) return test_live_mold(&abi);

    /* Full suite when invoked with no flags */
    run_offline_suite(&abi);
    int rc = test_live_envelopes(&abi);
    if (rc != 0) return rc;
    rc = test_live_ooda();
    if (rc != 0) return rc;
    rc = test_live_chess();
    if (rc != 0) return rc;
    rc = test_live_regressions(&abi);
    if (rc != 0) return rc;
    return test_live_mold(&abi);
}
