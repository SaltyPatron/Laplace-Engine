#include "test_common.h"

static void test_live_chess_block(PGconn *pg, const char *conninfo){
    /* Seed one Wave 2B game-altitude chess trajectory [P0..P4] via real cmd_witness so this test is 100% self-contained even on an empty DB. */
    extern int cmd_witness(int argc, char **argv);
    char pgn_path[512];
    const char *tmp = getenv("TEMP"); if (!tmp || !*tmp) tmp = getenv("TMPDIR"); if (!tmp || !*tmp) tmp = "/tmp";
    snprintf(pgn_path, sizeof pgn_path, "%s/laplace_test_2c_chess.pgn", tmp);
    FILE *pf = fopen(pgn_path, "wb");
    assert(pf != NULL);
    fputs("[Event \"Test2C\"]\n[Site \"Local\"]\n[Date \"2026.11.27\"]\n[Round \"1\"]\n[White \"A\"]\n[Black \"B\"]\n[Result \"1-0\"]\n\n1. e4 e5 2. Nf3 Nc6 1-0\n", pf);
    fclose(pf);
    char *wav[10] = { "witness", "-d", (char *)conninfo, "--as", "test-2c-chess", "--class", "StructuredCorpus", pgn_path, NULL };
    assert(cmd_witness(8, wav) == 0);
    remove(pgn_path);

    const char *start_fen = "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1";
    /* Verify bit-exact 4D coord & tier parity between lp_chess_coord_position() in C and PostgreSQL entity.coord */
    {
        Bd sb;
        assert(lp_chess_board_law_fen(&sb, start_fen, strlen(start_fen), lp_chess_law_named("Standard", 8)));
        lp_id spid; lp_chess_id_position(&sb, &spid);
        lp_coord c_local = { { 0, 0, 0, 0 } };
        int16_t t_local = 0;
        assert(lp_chess_coord_position(&sb, &c_local, &t_local) == 1 && t_local == 3);
        double xyzm_local[4], xyzm_db[4] = { 0 };
        uint8_t has_db = 0;
        lp_coord_xyzm(&c_local, xyzm_local);
        coords_of(pg, &spid, 1, xyzm_db, &has_db);
        assert(has_db == 1);
        for (int d = 0; d < 4; d++) assert(fabs(xyzm_local[d] - xyzm_db[d]) < 1e-15);
        printf("[PASS] Chess 4D position coordinate bit-exact parity with PostgreSQL entity.coord (tier=%d)\n", (int)t_local);
    }

    LpChessSearchPolicy spol = {
        .max_depth = 3, .quiesce_depth = 2, .max_nodes = 20000,
        .max_wall_us = 250000, .syzygy_pieces = 0, .book_weight = 100, .eval_scale = 1.0,
        .knn_k = 12, .frechet_weight = 100
    };
    LpChessSearchResult sres = { 0 };
    assert(lp_chess_search(pg, start_fen, "Standard", NULL, 0, 0, &spol, &sres) == 0);
    assert(sres.best_uci[0] != 0 && sres.db_probes >= 2 && sres.traj_curves > 0);
    printf("[PASS] Live substrate chess search (probes=%llu, best=%s, src=%s, curves=%d, nodes=%llu)\n",
           (unsigned long long)sres.db_probes, sres.best_uci, sres.source, sres.traj_curves, (unsigned long long)sres.nodes_searched);

    LpChessSearchPolicy spol_pure = spol;
    spol_pure.eval_scale = 0.0;
    LpChessSearchResult sres_pure = { 0 };
    assert(lp_chess_search(pg, start_fen, "Standard", NULL, 0, 0, &spol_pure, &sres_pure) == 0);
    assert(sres_pure.best_uci[0] != 0 && sres_pure.db_probes >= 2 && sres_pure.from_book == 1 && sres_pure.score_cp != 0 && sres_pure.traj_curves > 0);
    printf("[PASS] Live PURE substrate chess search (eval_scale=0.0, zero MAT[7]: probes=%llu, best=%s, cp=%d, curves=%d, src=%s)\n",
           (unsigned long long)sres_pure.db_probes, sres_pure.best_uci, sres_pure.score_cp, sres_pure.traj_curves, sres_pure.source);

    /* Out-of-book novel position (1. a4 e5 2. h4 d6 3. c3 Nc6 4. Rh3 — never in book): verify 4D GiST KNN4D + Fréchet trajectory field drives pure substrate search */
    const char *novel_fen = "r1bqkbnr/ppp2ppp/2np4/4p3/P6P/2P4R/1P1PPPP1/RNBQKBN1 b Qkq - 1 4";
    LpChessSearchResult sres_oob = { 0 };
    assert(lp_chess_search(pg, novel_fen, "Standard", NULL, 0, 0, &spol_pure, &sres_oob) == 0);
    assert(sres_oob.best_uci[0] != 0 && sres_oob.from_book == 0 && sres_oob.knn_hits > 0 && sres_oob.traj_curves > 0);
    assert(strcmp(sres_oob.source, "knn4d+frechet") == 0);
    printf("[PASS] Live OUT-OF-BOOK pure substrate search (4D GiST KNN4D + Fréchet, zero MAT[7]: knn=%d, curves=%d, best=%s, cp=%d, src=%s)\n",
           sres_oob.knn_hits, sres_oob.traj_curves, sres_oob.best_uci, sres_oob.score_cp, sres_oob.source);

    LpChessSearchResult scoped_empty = { 0 };
    assert(lp_chess_search(pg, start_fen, "Standard", NULL, 0, 1, &spol, &scoped_empty) == 0);
    assert(scoped_empty.best_uci[0] != 0 && scoped_empty.db_probes == 0);
    printf("[PASS] Live substrate chess search fail-closed on empty scope (db_probes=0)\n");
}


int test_live_chess(void){
    const char *conninfo = laplace_db();
    PGconn *pg = db_try(conninfo);
    if (!pg) {
        puts("[SKIP] Live chess tests skipped (PostgreSQL not reachable)");
        return 77;
    }
    printf("[INFO] Live chess connected to %s on %s\n", PQdb(pg), PQhost(pg));
    static const char *const CLEAN_NAMES[1] = { "test-2c-chess" };
    test_cleanup_witnesses(pg, CLEAN_NAMES, 1);
    test_live_chess_block(pg, conninfo);
    test_cleanup_witnesses(pg, CLEAN_NAMES, 1);
    PQfinish(pg);
    return 0;
}
