/* Native UCI protocol entrypoint: `laplace uci`
 * Direct zero-C# bridge for fastchess, cutechess-cli, lichess-bot, and interactive testing.
 * Strictly delegates to lp_chess_search (pure substrate trajectory + 4D Fréchet + Syzygy). */
#include "forward/query.h"
#include "chess_rules.h"
#include "chess_search.h"
#include "chess_tablebase.h"
#include "laplace/os.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int apply_uci_move(Bd *b, const char *uci){
    Mv all[LP_CHESS_MOVES];
    int na = lp_chess_gen(b, all);
    for (int i = 0; i < na; i++) {
        char cand[8];
        if (lp_chess_move_uci(&all[i], b, cand) == 0 && !strcmp(cand, uci)) {
            lp_chess_make(b, &all[i]);
            return 1;
        }
    }
    return 0;
}

static PGconn *uci_connect(const char *conn_arg){
    PGconn *pg = PQconnectdb((conn_arg && conn_arg[0]) ? conn_arg : laplace_db());
    if (pg && PQstatus(pg) != CONNECTION_OK) { PQfinish(pg); return NULL; }
    return pg;
}

int cmd_uci(int argc, char **argv){
    const char *conn_arg = NULL;
    const char *fw_arg = NULL;
    const char *tb_arg = NULL;
    int a = opts(argc, argv, (const Opt[]){
        { .flag = "-d", .kind = 's', .at = &conn_arg },
        { .flag = "--firmware", .kind = 's', .at = &fw_arg },
        { .flag = "-T", .kind = 's', .at = &tb_arg },
        { 0 }
    });
    (void)a;

    os_stdio_linebuf(stdout);
    if (fw_arg && *fw_arg) lp_chess_set_firmware_path(fw_arg);
    const char *tb_path = (tb_arg && *tb_arg) ? tb_arg : getenv("LAPLACE_SYZYGY");
    if (tb_path && *tb_path) lp_tablebase_set_dir(tb_path);

    PGconn *pg = uci_connect(conn_arg);
    char variant[64] = "Standard";
    Bd board;
    lp_chess_board_start(&board);
    uint64_t hist[512];
    int nhist = 0;
    hist[nhist++] = lp_chess_board_hash(&board);

    char line[8192];
    while (fgets(line, sizeof line, stdin)) {
        size_t len = strcspn(line, "\r\n");
        line[len] = 0;
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) continue;

        if (!strcmp(p, "uci")) {
            printf("id name Laplace Native Substrate\n");
            printf("id author Laplace\n");
            printf("option name SyzygyPath type string default %s\n", tb_path ? tb_path : "");
            printf("option name ChessFirmware type string default \n");
            printf("option name UCI_Variant type string default chess\n");
            printf("option name Threads type spin default 1 min 1 max 64\n");
            printf("option name Hash type spin default 64 min 1 max 4096\n");
            printf("uciok\n");
            fflush(stdout);
        } else if (!strcmp(p, "isready")) {
            if (!pg || PQstatus(pg) != CONNECTION_OK) {
                if (pg) PQfinish(pg);
                pg = uci_connect(conn_arg);
            }
            printf("readyok\n");
            fflush(stdout);
        } else if (!strcmp(p, "ucinewgame")) {
            lp_chess_board_start(&board);
            nhist = 0;
            hist[nhist++] = lp_chess_board_hash(&board);
        } else if (!strncmp(p, "setoption ", 10)) {
            char *nm = strstr(p, "name ");
            char *vl = strstr(p, " value ");
            if (nm && vl && vl > nm + 5) {
                char oname[128];
                size_t nl = (size_t)(vl - (nm + 5));
                if (nl >= sizeof oname) nl = sizeof oname - 1;
                memcpy(oname, nm + 5, nl); oname[nl] = 0;
                const char *oval = vl + 7;
                if (!strcmp(oname, "SyzygyPath") && *oval) lp_tablebase_set_dir(oval);
                else if (!strcmp(oname, "ChessFirmware") && *oval) lp_chess_set_firmware_path(oval);
                else if (!strcmp(oname, "UCI_Variant") && *oval) snprintf(variant, sizeof variant, "%s", oval);
            }
        } else if (!strncmp(p, "position ", 9)) {
            char *q = p + 9;
            while (*q == ' ') q++;
            const LpChessLaw *law = lp_chess_law_named(variant, strlen(variant));
            if (!strncmp(q, "startpos", 8)) {
                lp_chess_board_law_start(&board, law);
                q += 8;
            } else if (!strncmp(q, "fen ", 4)) {
                q += 4;
                char *mv = strstr(q, " moves ");
                size_t fl = mv ? (size_t)(mv - q) : strlen(q);
                if (!lp_chess_board_law_fen(&board, q, fl, law)) lp_chess_board_law_start(&board, law);
                q = mv ? mv : q + fl;
            }
            nhist = 0;
            hist[nhist++] = lp_chess_board_hash(&board);
            char *mv = strstr(q, "moves ");
            if (mv) {
                mv += 6;
                char *save = NULL;
                for (char *t = strtok_r(mv, " \t", &save); t; t = strtok_r(NULL, " \t", &save)) {
                    if (apply_uci_move(&board, t) && nhist < 512)
                        hist[nhist++] = lp_chess_board_hash(&board);
                }
            }
        } else if (!strncmp(p, "go", 2) && (p[2] == 0 || p[2] == ' ')) {
            LpChessSearchPolicy pol = lp_chess_search_policy();
            int64_t movetime = -1, wtime = -1, btime = -1, winc = 0, binc = 0;
            char *save = NULL;
            char *tok = strtok_r(p + 2, " \t", &save);
            while (tok) {
                char *v = NULL;
                if (!strcmp(tok, "movetime") && (v = strtok_r(NULL, " \t", &save))) movetime = strtoll(v, NULL, 10);
                else if (!strcmp(tok, "wtime") && (v = strtok_r(NULL, " \t", &save))) wtime = strtoll(v, NULL, 10);
                else if (!strcmp(tok, "btime") && (v = strtok_r(NULL, " \t", &save))) btime = strtoll(v, NULL, 10);
                else if (!strcmp(tok, "winc") && (v = strtok_r(NULL, " \t", &save))) winc = strtoll(v, NULL, 10);
                else if (!strcmp(tok, "binc") && (v = strtok_r(NULL, " \t", &save))) binc = strtoll(v, NULL, 10);
                else if (!strcmp(tok, "depth") && (v = strtok_r(NULL, " \t", &save))) pol.max_depth = (int32_t)strtol(v, NULL, 10);
                else if (!strcmp(tok, "nodes") && (v = strtok_r(NULL, " \t", &save))) pol.max_nodes = (uint64_t)strtoull(v, NULL, 10);
                tok = strtok_r(NULL, " \t", &save);
            }
            if (movetime > 0) {
                pol.max_wall_us = (uint64_t)movetime * 1000ULL;
            } else {
                int64_t rem = board.side == 0 ? wtime : btime;
                int64_t inc = board.side == 0 ? winc : binc;
                if (rem > 0) {
                    int64_t budget_ms = rem / 25 + (inc * 3) / 4;
                    if (budget_ms < 50) budget_ms = 50;
                    if (budget_ms > rem / 2) budget_ms = rem / 2;
                    pol.max_wall_us = (uint64_t)budget_ms * 1000ULL;
                }
            }

            if (!pg || PQstatus(pg) != CONNECTION_OK) {
                if (pg) PQfinish(pg);
                pg = uci_connect(conn_arg);
            }
            char fen[LP_CHESS_FEN];
            lp_chess_fen_of(&board, fen);
            LpChessSearchResult sr;
            memset(&sr, 0, sizeof sr);
            int rc = lp_chess_search_with_history(pg, fen, variant, NULL, 0, 0,
                                                  hist, nhist > 0 ? nhist - 1 : 0, &pol, &sr);
            if (rc == 0 && sr.best_uci[0]) {
                uint64_t ms = sr.wall_us / 1000ULL;
                uint64_t nps = ms > 0 ? (sr.nodes_searched * 1000ULL) / ms : sr.nodes_searched;
                printf("info depth %d score cp %d nodes %llu time %llu nps %llu string mode=%s syzygy=%d pv %s\n",
                       (int)sr.depth_reached, (int)sr.score_cp,
                       (unsigned long long)sr.nodes_searched,
                       (unsigned long long)ms, (unsigned long long)nps,
                       sr.source[0] ? sr.source : "substrate",
                       sr.from_syzygy, sr.best_uci);
                printf("bestmove %s\n", sr.best_uci);
            } else {
                printf("bestmove 0000\n");
            }
            fflush(stdout);
        } else if (!strcmp(p, "stop")) {
            /* Synchronous bounded search already completed. */
        } else if (!strcmp(p, "quit")) {
            break;
        }
    }

    if (pg) PQfinish(pg);
    return 0;
}
