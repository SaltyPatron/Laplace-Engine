/* Unified Gödel chess firmware auto-router and OODA legality/consequence verifier.
 * Routes conversational chess ("Hey Laplace... Pawn to E4", "1. e4", "Nf3", "e2e4", explicit FEN)
 * and chess.firmware-bound turns through chess_rules.c legality verification + lp_chess_search
 * (pure substrate trajectories + 4D Fréchet + Syzygy, zero classical eval). */
#include "chess_ooda.h"
#include "chess_rules.h"
#include "chess_search.h"
#include "chess_tablebase.h"
#include "laplace/os.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Simple in-process session board cache for multi-turn conversational chess. */
typedef struct {
    char session[128];
    char fen[LP_CHESS_FEN];
} ChessSessionEntry;

static ChessSessionEntry g_chess_sessions[64];
static int g_chess_session_count = 0;

static const char *session_get_fen(const char *session){
    if (!session || !*session) return NULL;
    for (int i = 0; i < g_chess_session_count; i++)
        if (!strcmp(g_chess_sessions[i].session, session)) return g_chess_sessions[i].fen;
    return NULL;
}

static void session_set_fen(const char *session, const char *fen){
    if (!session || !*session || !fen || !*fen) return;
    for (int i = 0; i < g_chess_session_count; i++) {
        if (!strcmp(g_chess_sessions[i].session, session)) {
            snprintf(g_chess_sessions[i].fen, sizeof g_chess_sessions[i].fen, "%s", fen);
            return;
        }
    }
    int slot = g_chess_session_count < 64 ? g_chess_session_count++ : 0;
    snprintf(g_chess_sessions[slot].session, sizeof g_chess_sessions[slot].session, "%s", session);
    snprintf(g_chess_sessions[slot].fen, sizeof g_chess_sessions[slot].fen, "%s", fen);
}

static int ci_eq(const char *a, const char *b){
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static int parse_square_tok(const char *tok){
    if (!tok) return -1;
    size_t n = strlen(tok);
    while (n > 0 && (tok[n - 1] == '.' || tok[n - 1] == ',' || tok[n - 1] == '!' || tok[n - 1] == '?' || tok[n - 1] == ';'))
        n--;
    if (n != 2) return -1;
    char f = (char)tolower((unsigned char)tok[0]);
    char r = tok[1];
    if (f < 'a' || f > 'h' || r < '1' || r > '8') return -1;
    return (r - '1') * 8 + (f - 'a');
}

static int piece_word_kind(const char *tok){
    if (ci_eq(tok, "pawn") || ci_eq(tok, "pawns")) return PAWN;
    if (ci_eq(tok, "knight") || ci_eq(tok, "horse")) return KNIGHT;
    if (ci_eq(tok, "bishop")) return BISHOP;
    if (ci_eq(tok, "rook") || ci_eq(tok, "castle")) return ROOK;
    if (ci_eq(tok, "queen")) return QUEEN;
    if (ci_eq(tok, "king")) return KING;
    return 0;
}

/* Try matching a UCI move (e.g. e2e4, e7e8q) against legal moves. */
static int match_uci_move(const Bd *b, const char *tok, size_t len, const Mv *all, int na){
    if (len < 4 || len > 5) return -1;
    char low[8];
    for (size_t i = 0; i < len; i++) low[i] = (char)tolower((unsigned char)tok[i]);
    low[len] = 0;
    if (low[0] < 'a' || low[0] > 'h' || low[1] < '1' || low[1] > '8' ||
        low[2] < 'a' || low[2] > 'h' || low[3] < '1' || low[3] > '8') return -1;
    for (int i = 0; i < na; i++) {
        char uci[8];
        if (lp_chess_move_uci(&all[i], b, uci) == 0 && !strcmp(uci, low)) return i;
    }
    return -1;
}

/* Parse conversational chess intent and match strictly against legal moves.
 * Returns:
 *   >= 0 : index into all[0..na-1] of matched legal move
 *   -1   : chess move intent detected, but NO legal move matches (illegal move!)
 *   -2   : no chess move intent in prompt */
static int parse_conversational_move(const Bd *b, const char *prompt, const Mv *all, int na,
                                     int force_chess, int in_chess_session, char *requested_out, size_t req_cap){
    if (requested_out && req_cap) requested_out[0] = 0;
    if (!prompt || !*prompt) return -2;

    char copy[1024];
    snprintf(copy, sizeof copy, "%s", prompt);
    char *toks[128];
    int ntok = 0;
    for (char *p = copy; *p && ntok < 128; ) {
        while (*p && (isspace((unsigned char)*p) || *p == ',' || *p == ';' || *p == ':' || *p == '"' || *p == '\'')) p++;
        if (!*p) break;
        toks[ntok++] = p;
        while (*p && !isspace((unsigned char)*p) && *p != ',' && *p != ';' && *p != ':' && *p != '"' && *p != '\'') p++;
        if (*p) *p++ = 0;
    }
    if (!ntok) return -2;

    /* 1. Natural phrasing: "<piece> [from <sq>] [to|takes|captures|x|on] <sq>" */
    for (int i = 0; i < ntok; i++) {
        if (ci_eq(toks[i], "castle") || ci_eq(toks[i], "castles") || ci_eq(toks[i], "castling")) {
            int want_qs = 0, explicit_side = 0;
            if (i + 1 < ntok && (ci_eq(toks[i + 1], "queenside") || ci_eq(toks[i + 1], "long"))) {
                want_qs = 1; explicit_side = 1;
            } else if (i + 1 < ntok && (ci_eq(toks[i + 1], "kingside") || ci_eq(toks[i + 1], "short"))) {
                explicit_side = 1;
            }
            if (force_chess || in_chess_session || explicit_side) {
                if (requested_out) snprintf(requested_out, req_cap, "%s", want_qs ? "O-O-O" : "O-O");
                int idx = lp_chess_san_match(b, want_qs ? "O-O-O" : "O-O", want_qs ? 5 : 3, all, na);
                return idx >= 0 ? idx : -1;
            }
            continue;
        }
        int pk = piece_word_kind(toks[i]);
        if (!pk) continue;
        int target_sq = -1, from_sq = -1;
        int saw_prep = 0;
        for (int j = i + 1; j < ntok && j <= i + 4; j++) {
            if (ci_eq(toks[j], "to") || ci_eq(toks[j], "on") || ci_eq(toks[j], "takes") ||
                ci_eq(toks[j], "captures") || ci_eq(toks[j], "x")) { saw_prep = 1; continue; }
            if (ci_eq(toks[j], "from") && j + 1 < ntok) {
                int s = parse_square_tok(toks[j + 1]);
                if (s >= 0) { from_sq = s; j++; continue; }
            }
            int s = parse_square_tok(toks[j]);
            if (s >= 0) { target_sq = s; break; }
        }
        if (target_sq >= 0 && (saw_prep || force_chess || pk != 0)) {
            if (requested_out) {
                char sqs[3] = { (char)('a' + (target_sq & 7)), (char)('1' + (target_sq >> 3)), 0 };
                snprintf(requested_out, req_cap, "%s to %s", toks[i], sqs);
            }
            int match = -1;
            for (int m = 0; m < na; m++) {
                if (all[m].castle || all[m].drop) continue;
                if (all[m].to != target_sq) continue;
                if (abs(b->sq[all[m].from]) != pk) continue;
                if (from_sq >= 0 && all[m].from != from_sq) continue;
                match = m;
                break;
            }
            return match >= 0 ? match : -1;
        }
    }

    /* 2. Explicit chess context + SAN or UCI token (e.g. "1. e4", "play Nf3", "chess e2e4", or verifier==chess) */
    int has_chess_cue = force_chess;
    for (int i = 0; i < ntok && !has_chess_cue; i++) {
        if (ci_eq(toks[i], "chess") || ci_eq(toks[i], "play") || ci_eq(toks[i], "move") ||
            ci_eq(toks[i], "1.") || ci_eq(toks[i], "fen") || ci_eq(toks[i], "O-O") || ci_eq(toks[i], "O-O-O"))
            has_chess_cue = 1;
    }
    if (!has_chess_cue && ntok <= 2) has_chess_cue = 1;

    if (has_chess_cue) {
        for (int i = ntok - 1; i >= 0; i--) {
            char *t = toks[i];
            size_t l = strlen(t);
            while (l > 0 && (t[l - 1] == '.' || t[l - 1] == '!' || t[l - 1] == '?')) l--;
            if (l == 0) continue;
            int u = match_uci_move(b, t, l, all, na);
            if (u >= 0) {
                if (requested_out) snprintf(requested_out, req_cap, "%.*s", (int)l, t);
                return u;
            }
            int s = lp_chess_san_match(b, t, l, all, na);
            if (s >= 0) {
                if (requested_out) snprintf(requested_out, req_cap, "%.*s", (int)l, t);
                return s;
            }
        }
        if (force_chess) {
            if (requested_out) snprintf(requested_out, req_cap, "%s", toks[ntok - 1]);
            return -1;
        }
    }
    return -2;
}

static void init_chess_runtime_once(void){
    static int inited = 0;
    if (inited) return;
    inited = 1;
    const char *env_tb = getenv("LAPLACE_SYZYGY");
    if (env_tb && *env_tb) lp_tablebase_set_dir(env_tb);
}

int lp_chess_ooda_try_turn(const LpForwardRequest *req, const Firmware *fw, LpForwardResult *out){
    if (!req || !out) return 0;
    int force_chess = (fw && !strcmp(fw->verifier, "chess")) || (req->chess_fen && req->chess_fen[0]);

    char prompt_buf[1024] = "";
    if (req->prompt_text && req->prompt_len > 0) {
        size_t cp = req->prompt_len < sizeof(prompt_buf) - 1 ? req->prompt_len : sizeof(prompt_buf) - 1;
        memcpy(prompt_buf, req->prompt_text, cp);
        prompt_buf[cp] = 0;
    }

    /* Quick pre-filter when not forced by chess.firmware or explicit chess_fen. */
    if (!force_chess && !prompt_buf[0]) return 0;

    Bd b;
    const char *start_fen = (req->chess_fen && req->chess_fen[0]) ? req->chess_fen : session_get_fen(req->session);
    if (start_fen && start_fen[0]) {
        if (!lp_chess_board_fen(&b, start_fen, strlen(start_fen), 0)) lp_chess_board_start(&b);
    } else {
        lp_chess_board_start(&b);
    }

    Mv all[LP_CHESS_MOVES];
    int na = lp_chess_gen(&b, all);
    char req_move[64] = "";
    int in_chess_session = (start_fen != NULL && start_fen[0] != 0);
    int mv_idx = parse_conversational_move(&b, prompt_buf, all, na, force_chess, in_chess_session, req_move, sizeof req_move);
    if (mv_idx == -2) return 0; /* Not a chess turn */

    init_chess_runtime_once();
    lp_id cur_id;
    lp_chess_id_position(&b, &cur_id);
    char cur_fen[LP_CHESS_FEN];
    lp_chess_fen_of(&b, cur_fen);

    if (mv_idx < 0) {
        /* OODA Chess Verifier: reject illegal move honestly, never hallucinate a reply. */
        out->prompt_id = cur_id;
        out->ooda_verified = 0;
        out->ooda_rounds_run = 1;
        snprintf(out->disposition, sizeof out->disposition, "rejected: illegal_chess_move");
        char msg[512];
        int len = snprintf(msg, sizeof msg,
                           "Illegal chess move \"%s\" from position %s (%d legal moves available).",
                           req_move[0] ? req_move : prompt_buf, cur_fen, na);
        out->text = malloc((size_t)len + 1);
        if (out->text) { memcpy(out->text, msg, (size_t)len + 1); out->text_len = (size_t)len; }
        if (req->trace_out) fprintf(req->trace_out, "CHESS-OODA %s\nREALIZE    \"%s\"\n", out->disposition, msg);
        out->exit_code = 0;
        return 1;
    }

    char user_san[16], user_uci[8];
    lp_chess_san_of(&b, &all[mv_idx], all, na, 1, user_san);
    lp_chess_move_uci(&all[mv_idx], &b, user_uci);
    lp_chess_make(&b, &all[mv_idx]);

    lp_id after_user_id;
    lp_chess_id_position(&b, &after_user_id);
    char after_user_fen[LP_CHESS_FEN];
    lp_chess_fen_of(&b, after_user_fen);
    out->prompt_id = after_user_id;

    int res = lp_chess_result(&b);
    if (res != LP_CHESS_ON) {
        static const char *const RSTR[] = { "*", "1-0", "0-1", "1/2-1/2" };
        lp_mask256 fm = lp_chess_board_form_mask(&b);
        char desc[512]; lp_chess_form_mask_describe(&fm, desc, sizeof desc);
        if (req->session) session_set_fen(req->session, after_user_fen);
        out->response_id = after_user_id;
        out->ooda_verified = 1;
        out->ooda_rounds_run = 1;
        snprintf(out->disposition, sizeof out->disposition, "answered: chess_terminal");
        char msg[1024];
        int len = snprintf(msg, sizeof msg, "Played %s (%s). Game over: %s. FEN: %s | form: %s",
                           user_san, user_uci, RSTR[res], after_user_fen, desc);
        out->text = malloc((size_t)len + 1);
        if (out->text) { memcpy(out->text, msg, (size_t)len + 1); out->text_len = (size_t)len; }
        if (req->trace_out) fprintf(req->trace_out, "CHESS-OODA %s\nREALIZE    \"%s\"\n", out->disposition, msg);
        out->exit_code = 0;
        return 1;
    }

    PGconn *pg = req->pg;
    int own_pg = 0;
    if (!pg) {
        pg = PQconnectdb((req->conninfo && req->conninfo[0]) ? req->conninfo : laplace_db());
        if (pg && PQstatus(pg) != CONNECTION_OK) { PQfinish(pg); pg = NULL; }
        own_pg = (pg != NULL);
    }

    LpChessSearchResult sr;
    memset(&sr, 0, sizeof sr);
    int src = lp_chess_search(pg, after_user_fen, "Standard",
                              req->witness_scope, req->nwitness_scope, req->witness_scoped,
                              NULL, &sr);
    if (own_pg && pg) PQfinish(pg);

    if (src != 0 || !sr.best_uci[0]) {
        out->ooda_verified = 0;
        out->ooda_rounds_run = 1;
        snprintf(out->disposition, sizeof out->disposition, "abstained: chess_search_failed");
        out->exit_code = 1;
        snprintf(out->error, sizeof out->error, "lp_chess_search failed (rc=%d)", src);
        return 1;
    }

    /* Apply Laplace's verified reply move and compute its structural form mask. */
    Mv rep_all[LP_CHESS_MOVES];
    int nrep = lp_chess_gen(&b, rep_all);
    int ridx = match_uci_move(&b, sr.best_uci, strlen(sr.best_uci), rep_all, nrep);
    if (ridx >= 0) lp_chess_make(&b, &rep_all[ridx]);
    char reply_fen[LP_CHESS_FEN];
    lp_chess_fen_of(&b, reply_fen);
    lp_id reply_id;
    lp_chess_id_position(&b, &reply_id);
    lp_mask256 fm = lp_chess_board_form_mask(&b);
    char desc[512]; lp_chess_form_mask_describe(&fm, desc, sizeof desc);
    if (req->session) session_set_fen(req->session, reply_fen);

    out->response_id = reply_id;
    out->ooda_verified = 1;
    out->ooda_rounds_run = 1;
    snprintf(out->disposition, sizeof out->disposition, "answered: chess_ooda");

    char msg[1536];
    int len = snprintf(msg, sizeof msg,
                       "%s (%s) [after %s (%s)] | score %d cp | depth %d | nodes %llu | mode %s | FEN: %s | form: %s",
                       sr.best_san[0] ? sr.best_san : sr.best_uci, sr.best_uci,
                       user_san, user_uci,
                       (int)sr.score_cp, (int)sr.depth_reached,
                       (unsigned long long)sr.nodes_searched,
                       sr.source[0] ? sr.source : "substrate",
                       reply_fen, desc);
    out->text = malloc((size_t)len + 1);
    if (out->text) { memcpy(out->text, msg, (size_t)len + 1); out->text_len = (size_t)len; }
    if (req->trace_out) fprintf(req->trace_out, "CHESS-OODA %s\nREALIZE    \"%s\"\n", out->disposition, msg);
    out->exit_code = 0;
    return 1;
}
