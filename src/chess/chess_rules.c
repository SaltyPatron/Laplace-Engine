/* Chess's rules and the IDs of its content (chess_rules.h): the board, legal moves under a law, SAN, FEN, and a
 * position's, move's and line's IDs computed from the codepoints alone (Native's lp_id_*), the same bytes the node table
 * composes when a file is read (chess.c). Built into laplace_engine_reader, so every reader names a position as the
 * ingest does.
 *
 * One implementation of every law firmware/chess.firmware declares: a law is its axes (chess_rules.h LpChessLaw), never
 * a name this code branches on. Standard is the law of all axes off but castling; a NULL law is Standard. */
#include "chess_rules.h"
#include "laplace/tier0.h"
#include "laplace/os.h"
#include <stdio.h>
#include <string.h>
#include <tree_sitter/api.h>

/* ---- the board */
static const int KN[8][2] = { {1,2},{2,1},{2,-1},{1,-2},{-1,-2},{-2,-1},{-2,1},{-1,2} }, KG[8][2] = { {1,0},{1,1},{0,1},{-1,1},{-1,0},{-1,-1},{0,-1},{1,-1} };
static const int DIAG[4][2] = { {1,1},{1,-1},{-1,1},{-1,-1} }, ORTH[4][2] = { {1,0},{-1,0},{0,1},{0,-1} };
static int on(int f, int r){ return f >= 0 && f < 8 && r >= 0 && r < 8; }
static uint64_t bit(int s){ return (uint64_t)1 << s; }
static int castles(const LpChessLaw *w){ return !w || w->castles; }
/* Whether colour by attacks square s. */
static int attacked(const Bd *b, int s, int by){
    int f = s & 7, r = s >> 3, sg = by ? -1 : 1;
    int pr = r - (by ? -1 : 1);                                               /* a pawn of by attacks s from the rank behind it */
    for (int df = -1; df <= 1; df += 2) if (on(f + df, pr) && b->sq[pr * 8 + f + df] == sg * PAWN) return 1;
    for (int i = 0; i < 8; i++) { int ff = f + KN[i][0], rr = r + KN[i][1]; if (on(ff, rr) && b->sq[rr * 8 + ff] == sg * KNIGHT) return 1; }
    for (int i = 0; i < 8; i++) { int ff = f + KG[i][0], rr = r + KG[i][1]; if (on(ff, rr) && b->sq[rr * 8 + ff] == sg * KING) return 1; }
    for (int i = 0; i < 4; i++) for (int ff = f + DIAG[i][0], rr = r + DIAG[i][1]; on(ff, rr); ff += DIAG[i][0], rr += DIAG[i][1]) { int8_t p = b->sq[rr * 8 + ff]; if (!p) continue; if (p == sg * BISHOP || p == sg * QUEEN) return 1; break; }
    for (int i = 0; i < 4; i++) for (int ff = f + ORTH[i][0], rr = r + ORTH[i][1]; on(ff, rr); ff += ORTH[i][0], rr += ORTH[i][1]) { int8_t p = b->sq[rr * 8 + ff]; if (!p) continue; if (p == sg * ROOK || p == sg * QUEEN) return 1; break; }
    return 0;
}
static int adjacent(int a, int b){ return abs((a & 7) - (b & 7)) <= 1 && abs((a >> 3) - (b >> 3)) <= 1; }
/* Whether colour c's king is in check: attacked where it stands. A law whose king is a piece as any other has no check;
 * where captures explode, kings side by side are not in check (neither can take the other). */
int in_check(const Bd *b, int c){
    const LpChessLaw *w = b->law; if (w && w->unroyal) return 0;
    int k = king_sq(b, c); if (k < 0) return 0;
    if (w && w->explodes) { int o = king_sq(b, !c); if (o >= 0 && adjacent(k, o)) return 0; }
    return attacked(b, k, !c);
}
/* Castling rights only where their rook still stands on its file of the back rank, under a king that stands there. */
static void rights_held(Bd *b){
    for (int c = 0; c < 2; c++) { if (!b->rights[c]) continue; int back = c ? 56 : 0, ks = king_sq(b, c); int8_t rk = c ? -ROOK : ROOK;
        if (ks < 0 || (ks & ~7) != back) { b->rights[c] = 0; continue; }
        for (int f = 0; f < 8; f++) if ((b->rights[c] & (1u << f)) && b->sq[back + f] != rk) b->rights[c] &= (uint8_t)~(1u << f); }
}
void make(Bd *b, const Mv *m){
    const LpChessLaw *w = b->law; int c = b->side, back = c ? 56 : 0;
    if (m->drop) {
        b->sq[m->to] = (int8_t)(c ? -m->drop : m->drop); if (b->hand[c][m->drop]) b->hand[c][m->drop]--; b->promoted &= ~bit(m->to);
        b->ep = -1; b->side = (uint8_t)!c;
    } else if (m->castle) {
        int ks = m->from, rs = m->to, kingside = (rs & 7) > (ks & 7); int8_t k = b->sq[ks], rk = b->sq[rs];
        b->sq[ks] = 0; b->sq[rs] = 0; b->sq[back + (kingside ? 6 : 2)] = k; b->sq[back + (kingside ? 5 : 3)] = rk;
        b->promoted &= ~(bit(ks) | bit(rs));
        b->rights[c] = 0; b->ep = -1; b->side = (uint8_t)!c;
    } else {
        int8_t p = b->sq[m->from]; int capsq = m->ep ? (m->from & ~7) | (m->to & 7) : m->to; int8_t cap = b->sq[capsq];
        if (cap && w && w->drops) { int kind = (b->promoted & bit(capsq)) ? PAWN : abs(cap); if (kind != KING && b->hand[c][kind] < 255) b->hand[c][kind]++; }
        int promoted = (b->promoted & bit(m->from)) != 0 || m->promo;
        b->promoted &= ~(bit(m->from) | bit(capsq) | bit(m->to));
        if ((p == KING || p == -KING) && castles(w)) b->rights[c] = 0;
        b->sq[m->to] = m->promo ? (int8_t)(c ? -m->promo : m->promo) : p; b->sq[m->from] = 0;
        if (m->ep) b->sq[capsq] = 0;
        if (promoted && w && w->drops) b->promoted |= bit(m->to);
        if (cap && w && w->explodes) {                                         /* the taker goes with what it took, and every piece but a pawn beside */
            int f = m->to & 7, r = m->to >> 3; b->sq[m->to] = 0;
            for (int i = 0; i < 8; i++) { int ff = f + KG[i][0], rr = r + KG[i][1]; if (!on(ff, rr)) continue; int8_t q = b->sq[rr * 8 + ff]; if (q && abs(q) != PAWN) b->sq[rr * 8 + ff] = 0; } }
        b->ep = -1; if ((p == PAWN || p == -PAWN) && abs((m->to >> 3) - (m->from >> 3)) == 2) b->ep = (int8_t)((m->from + m->to) / 2);
        b->side = (uint8_t)!c;
    }
    rights_held(b);
    if (w && w->checks && in_check(b, b->side) && b->checks[c] < 255) b->checks[c]++;
}
static int capture_of(const Bd *b, const Mv *m){ return !m->castle && !m->drop && (b->sq[m->to] || m->ep); }
static int on_goal(const Bd *b, int c){ int k = king_sq(b, c); return k >= 0 && b->law && (b->law->goal & bit(k)); }
/* Every move by the side to move's pieces and hand, before whether it leaves its own king attacked. */
static int pseudo(const Bd *b, Mv *ps){
    const LpChessLaw *w = b->law; int n = 0, c = b->side, sg = c ? -1 : 1;
    #define ADD(F, T, PR, CA, EP, DR) do { if (n < LP_CHESS_MOVES) { ps[n].from = (uint8_t)(F); ps[n].to = (uint8_t)(T); ps[n].promo = (uint8_t)(PR); ps[n].castle = (uint8_t)(CA); ps[n].ep = (uint8_t)(EP); ps[n].drop = (uint8_t)(DR); n++; } } while (0)
    int top = w && w->king_promotes ? KING : QUEEN;
    for (int s = 0; s < 64; s++) { int8_t p = b->sq[s]; if (!p || colour_of(p) != c) continue; int a = abs(p), f = s & 7, r = s >> 3;
        if (a == PAWN) { int dr = c ? -1 : 1, last = c ? 0 : 7, start = c ? 6 : 1, first = c ? 7 : 0;
            if (on(f, r + dr) && !b->sq[(r + dr) * 8 + f]) {
                if (r + dr == last) for (int pr = KNIGHT; pr <= top; pr++) ADD(s, (r + dr) * 8 + f, pr, 0, 0, 0); else ADD(s, (r + dr) * 8 + f, 0, 0, 0, 0);
                if ((r == start || (r == first && w && w->first_double)) && on(f, r + 2 * dr) && !b->sq[(r + 2 * dr) * 8 + f]) ADD(s, (r + 2 * dr) * 8 + f, 0, 0, 0, 0); }
            for (int df = -1; df <= 1; df += 2) { if (!on(f + df, r + dr)) continue; int t = (r + dr) * 8 + f + df;
                if (b->sq[t] && colour_of(b->sq[t]) != c) { if (r + dr == last) for (int pr = KNIGHT; pr <= top; pr++) ADD(s, t, pr, 0, 0, 0); else ADD(s, t, 0, 0, 0, 0); }
                else if (t == b->ep && !b->sq[t] && b->sq[(r * 8) + f + df] == -sg * PAWN) ADD(s, t, 0, 0, 1, 0); } }
        else if (a == KNIGHT || a == KING) { const int (*d)[2] = a == KNIGHT ? KN : KG;
            for (int i = 0; i < 8; i++) { int ff = f + d[i][0], rr = r + d[i][1]; if (!on(ff, rr)) continue; int8_t q = b->sq[rr * 8 + ff]; if (q && colour_of(q) == c) continue; ADD(s, rr * 8 + ff, 0, 0, 0, 0); } }
        else { for (int k = 0; k < 2; k++) { if ((k == 0 && a == ROOK) || (k == 1 && a == BISHOP)) continue; const int (*d)[2] = k ? ORTH : DIAG;
                for (int i = 0; i < 4; i++) for (int ff = f + d[i][0], rr = r + d[i][1]; on(ff, rr); ff += d[i][0], rr += d[i][1]) { int8_t q = b->sq[rr * 8 + ff];
                    if (q && colour_of(q) == c) break; ADD(s, rr * 8 + ff, 0, 0, 0, 0); if (q) break; } } } }
    /* castling: the king and its rook on the back rank, the squares each crosses empty but for the two of them, and
     * the king in check on none of the squares from where it stands to where it ends */
    int back = c ? 56 : 0, ks = king_sq(b, c);
    if (castles(w) && ks >= 0 && (ks & ~7) == back && b->rights[c] && !in_check(b, c))
        for (int rf = 0; rf < 8; rf++) { if (!(b->rights[c] & (1u << rf))) continue; int rs = back + rf; if (b->sq[rs] != sg * ROOK) continue;
            int kingside = rf > (ks & 7), kd = back + (kingside ? 6 : 2), rd = back + (kingside ? 5 : 3), ok = 1;
            int lo = ks < kd ? ks : kd, hi = ks < kd ? kd : ks; for (int s = lo; s <= hi && ok; s++) if (s != ks && s != rs && b->sq[s]) ok = 0;
            lo = rs < rd ? rs : rd; hi = rs < rd ? rd : rs; for (int s = lo; s <= hi && ok; s++) if (s != ks && s != rs && b->sq[s]) ok = 0;
            lo = ks < kd ? ks : kd; hi = ks < kd ? kd : ks;
            for (int s = lo; s <= hi && ok; s++) { Bd t = *b; t.sq[ks] = 0; t.sq[rs] = 0; t.sq[s] = (int8_t)(sg * KING); if (in_check(&t, c)) ok = 0; }
            if (ok) ADD(ks, rs, 0, 1, 0, 0); }
    /* drops: a piece in hand onto an empty square, a pawn never onto its first or last rank */
    if (w && w->drops) for (int kind = PAWN; kind <= QUEEN; kind++) { if (!b->hand[c][kind]) continue;
        for (int s = 0; s < 64; s++) if (!b->sq[s] && (kind != PAWN || ((s >> 3) != 0 && (s >> 3) != 7))) ADD(s, s, 0, 0, 0, kind); }
    #undef ADD
    return n;
}
/* The legal moves, before whether the game has ended. */
static int legal(const Bd *b, Mv *out){
    const LpChessLaw *w = b->law; Mv ps[LP_CHESS_MOVES]; int n = pseudo(b, ps), c = b->side, k = 0;
    for (int i = 0; i < n; i++) {
        if (!(w && w->unroyal)) { Bd t = *b; make(&t, &ps[i]);
            if (w && w->explodes) { if (king_sq(b, c) >= 0 && king_sq(&t, c) < 0) continue; if (king_sq(&t, !c) >= 0 && in_check(&t, c)) continue; }
            else if (in_check(&t, c)) continue;
            if (w && w->no_check && in_check(&t, !c)) continue; }
        out[k++] = ps[i]; }
    if (w && w->forced) { int any = 0; for (int i = 0; i < k && !any; i++) any = capture_of(b, &out[i]);
        if (any) { int j = 0; for (int i = 0; i < k; i++) if (capture_of(b, &out[i])) out[j++] = out[i]; k = j; } }
    return k;
}
/* Whether the game has ended by its law before any move: checks given, a king exploded, a king on the goal. */
static int ended(const Bd *b){
    const LpChessLaw *w = b->law; if (!w) return 0;
    if (w->checks && (b->checks[0] >= w->checks || b->checks[1] >= w->checks)) return 1;
    if (w->explodes && ((king_sq(b, 0) < 0) != (king_sq(b, 1) < 0))) return 1;
    if (w->goal) { int g0 = on_goal(b, 0), g1 = on_goal(b, 1);
        if (!w->goal_answered) return g0 || g1;
        if (g1) return 1;
        if (g0) { if (b->side == 0) return 1; Mv m[LP_CHESS_MOVES]; int n = legal(b, m);       /* Black answers if its king can reach the goal */
            for (int i = 0; i < n; i++) if (abs(b->sq[m[i].from]) == KING && !m[i].drop && (w->goal & bit(m[i].to))) return 0;
            return 1; } }
    return 0;
}
/* Every legal move, castling as each rook the side may castle with (Chess960's rule holds Standard's). */
int gen(const Bd *b, Mv *out){ return ended(b) ? 0 : legal(b, out); }
int lp_chess_pseudo(const Bd *b, Mv *out){ return ended(b) ? 0 : pseudo(b, out); }
static int pieces_of(const Bd *b, int c){ int n = 0; for (int s = 0; s < 64; s++) n += b->sq[s] && colour_of(b->sq[s]) == c; for (int k = PAWN; k <= QUEEN; k++) n += b->hand[c][k]; return n; }
int lp_chess_result(const Bd *b){
    const LpChessLaw *w = b->law; int c = b->side;
    if (ended(b)) {
        if (w->checks && b->checks[0] >= w->checks) return LP_CHESS_WHITE;
        if (w->checks && b->checks[1] >= w->checks) return LP_CHESS_BLACK;
        if (w->explodes && king_sq(b, 0) < 0) return LP_CHESS_BLACK;
        if (w->explodes && king_sq(b, 1) < 0) return LP_CHESS_WHITE;
        int g0 = on_goal(b, 0), g1 = on_goal(b, 1);
        if (g0 && g1) return LP_CHESS_DRAW;
        return g1 ? LP_CHESS_BLACK : LP_CHESS_WHITE; }
    Mv m[LP_CHESS_MOVES]; if (legal(b, m)) return LP_CHESS_ON;
    if (w && w->unroyal) return c ? LP_CHESS_BLACK : LP_CHESS_WHITE;               /* no move left: the side to move has won */
    if (!pieces_of(b, c)) return c ? LP_CHESS_WHITE : LP_CHESS_BLACK;              /* nothing left to move (Horde's White) */
    if (in_check(b, c)) return c ? LP_CHESS_WHITE : LP_CHESS_BLACK;                /* mate */
    return LP_CHESS_DRAW;                                                          /* stalemate */
}
/* SAN, as the PGN standard writes it (8.2.3), its check or mate mark with it when check is set; a drop as P@e4. */
void san_of(const Bd *b, const Mv *m, const Mv *all, int nall, int check, char *out){
    char *o = out; int8_t p = b->sq[m->from]; int a = abs(p);
    if (m->drop) { *o++ = PIECES[m->drop]; *o++ = '@'; *o++ = (char)('a' + (m->to & 7)); *o++ = (char)('1' + (m->to >> 3)); }
    else if (m->castle) o += sprintf(o, (m->to & 7) > (m->from & 7) ? "O-O" : "O-O-O");
    else {
        int cap = b->sq[m->to] != 0 || m->ep;
        if (a == PAWN) { if (cap) { *o++ = (char)('a' + (m->from & 7)); *o++ = 'x'; } }
        else { *o++ = PIECES[a]; int same = 0, file = 0, rank = 0;
            for (int i = 0; i < nall; i++) { const Mv *x = &all[i]; if (x->castle || x->drop || x->to != m->to || x->from == m->from || abs(b->sq[x->from]) != a) continue;
                same = 1; if ((x->from & 7) == (m->from & 7)) file = 1; if ((x->from >> 3) == (m->from >> 3)) rank = 1; }
            if (same) { if (!file) *o++ = (char)('a' + (m->from & 7)); else if (!rank) *o++ = (char)('1' + (m->from >> 3)); else { *o++ = (char)('a' + (m->from & 7)); *o++ = (char)('1' + (m->from >> 3)); } }
            if (cap) *o++ = 'x'; }
        *o++ = (char)('a' + (m->to & 7)); *o++ = (char)('1' + (m->to >> 3));
        if (m->promo) { *o++ = '='; *o++ = PIECES[m->promo]; } }
    if (check) { Bd t = *b; make(&t, m); if (in_check(&t, t.side)) { Mv r[LP_CHESS_MOVES]; *o++ = gen(&t, r) ? '+' : '#'; } }
    *o = 0;
}
/* The legal move a SAN token names, or -1: its suffix annotations and check or mate mark taken off as written. */
int san_match(const Bd *b, const char *written, size_t n, const Mv *all, int nall){
    while (n && (written[n - 1] == '!' || written[n - 1] == '?')) n--;
    while (n && (written[n - 1] == '+' || written[n - 1] == '#')) n--;
    if (!n || n > 31) return -1;
    char tok[32]; memcpy(tok, written, n); tok[n] = 0;
    char t[32]; size_t l = 0; for (const char *c = tok; *c && l < 31; c++) t[l++] = *c == '0' ? 'O' : *c; t[l] = 0;     /* 0-0: the PGN standard's O-O written with zeros */
    if (!strchr(tok, '-')) for (size_t i = 0; i < l; i++) if (t[i] == 'O') t[i] = '0';
    char s[32];
    for (int i = 0; i < nall; i++) { san_of(b, &all[i], all, nall, 0, s); if (!strcmp(s, t)) return i; }
    /* a drop with its pawn's letter left out (@e4), as the import format of some sites writes it */
    const char *at = strchr(t, '@');
    if (at) { int kind = PAWN; if (at != t) { const char *w = at == t + 1 && t[0] != '.' ? strchr(PIECES, t[0]) : NULL; if (!w || !*w) return -1; kind = (int)(w - PIECES); }
        if (strlen(at + 1) != 2 || at[1] < 'a' || at[1] > 'h' || at[2] < '1' || at[2] > '8') return -1; int to = (at[1] - 'a') + 8 * (at[2] - '1');
        for (int i = 0; i < nall; i++) if (all[i].drop == kind && all[i].to == to) return i;
        return -1; }
    /* as the import format allows: the piece's square over-specified, or a promotion without its = */
    int pc = PAWN, ff = -1, fr = -1, to = -1, pr = 0; const char *c = t;
    if (strchr("NBRQK", *c) && *c) { pc = (int)(strchr(PIECES, *c) - PIECES); c++; }
    char sq[8]; int ns = 0; for (const char *d = c; *d && ns < 6; d++) if ((*d >= 'a' && *d <= 'h') || (*d >= '1' && *d <= '8')) sq[ns++] = *d; else if (*d == '=' || *d == 'x' || *d == '-') continue; else if (strchr("NBRQK", *d)) { pr = (int)(strchr(PIECES, *d) - PIECES); break; } else return -1;
    if (ns < 2) return -1; to = (sq[ns - 2] - 'a') + 8 * (sq[ns - 1] - '1'); if (to < 0 || to > 63) return -1;
    for (int k = 0; k < ns - 2; k++) { if (sq[k] >= 'a' && sq[k] <= 'h') ff = sq[k] - 'a'; else fr = sq[k] - '1'; }
    int hit = -1;
    for (int i = 0; i < nall; i++) { const Mv *m = &all[i]; if (m->castle || m->drop || m->to != to || abs(b->sq[m->from]) != pc || m->promo != pr) continue;
        if (ff >= 0 && (m->from & 7) != ff) continue; if (fr >= 0 && (m->from >> 3) != fr) continue; if (hit >= 0) return -1; hit = i; }
    return hit;
}
void board_start(Bd *b){
    memset(b, 0, sizeof *b); const char *back = "RNBQKBNR";
    for (int f = 0; f < 8; f++) { int8_t p = (int8_t)(strchr(PIECES, back[f]) - PIECES); b->sq[f] = p; b->sq[56 + f] = (int8_t)-p; b->sq[8 + f] = PAWN; b->sq[48 + f] = -PAWN; }
    b->rights[0] = b->rights[1] = (1u << 0) | (1u << 7); b->ep = -1;
}
int board_law_start(Bd *b, const LpChessLaw *law){
    if (law && law->start[0]) return board_law_fen(b, law->start, strlen(law->start), law);
    board_start(b); b->law = law; b->c960 = (uint8_t)(law && law->c960); if (!castles(law)) b->rights[0] = b->rights[1] = 0;
    return 1;
}
static int digits(const char *s, size_t n, unsigned *v){ if (!n || n > 3) return 0; *v = 0; for (size_t i = 0; i < n; i++) { if (s[i] < '0' || s[i] > '9') return 0; *v = *v * 10 + (unsigned)(s[i] - '0'); } return 1; }
/* A FEN under a law (chess_rules.h). KQkq name the outermost rook on that side of the king, a file letter (Shredder-FEN)
 * that file's rook; under Standard's castling only a king on e and rooks on a and h castle. */
int board_law_fen(Bd *b, const char *fen, size_t n, const LpChessLaw *law){
    memset(b, 0, sizeof *b); b->ep = -1; b->law = law; int c960 = law && law->c960; b->c960 = (uint8_t)c960; size_t i = 0; int r = 7, f = 0, last = -1;
    for (; i < n && fen[i] != ' ' && fen[i] != '['; i++) { char ch = fen[i];
        if (r < 0) { const char *pc = strchr(PIECES, toupper((unsigned char)ch)); if (!pc || ch == '.' || pc - PIECES == KING) return 0;   /* a ninth rank: the pieces in hand */
            b->hand[isupper((unsigned char)ch) ? 0 : 1][pc - PIECES]++; continue; }
        if (ch == '/') { if (f != 8) return 0; r--; f = 0; continue; }
        if (ch == '~') { if (last < 0) return 0; b->promoted |= bit(last); continue; }
        if (ch >= '1' && ch <= '8') { f += ch - '0'; if (f > 8) return 0; last = -1; continue; }
        const char *pc = strchr(PIECES, toupper((unsigned char)ch)); if (!pc || ch == '.' || f > 7) return 0;
        last = r * 8 + f; b->sq[r * 8 + f++] = (int8_t)((pc - PIECES) * (isupper((unsigned char)ch) ? 1 : -1)); }
    if (!(r == 0 && f == 8) && !(r == -1 && f == 0)) return 0;
    if (i < n && fen[i] == '[') { for (i++; i < n && fen[i] != ']'; i++) { const char *pc = strchr(PIECES, toupper((unsigned char)fen[i])); if (fen[i] == '-') continue;
            if (!pc || fen[i] == '.' || pc - PIECES == KING) return 0; b->hand[isupper((unsigned char)fen[i]) ? 0 : 1][pc - PIECES]++; }
        if (i >= n) return 0; i++; }
    while (i < n && fen[i] == ' ') i++; if (i >= n) return 0; b->side = fen[i] == 'b'; i++;
    while (i < n && fen[i] == ' ') i++;
    for (; i < n && fen[i] != ' '; i++) { char ch = fen[i]; if (ch == '-' || !castles(law)) continue; int c = islower((unsigned char)ch) ? 1 : 0, back = c ? 56 : 0, ks = king_sq(b, c); if (ks < 0 || (ks & ~7) != back) continue;
        int8_t rk = c ? -ROOK : ROOK; char u = (char)toupper((unsigned char)ch);
        if (u == 'K' || u == 'Q') { int found = -1;
            if (!c960) { int rf = u == 'K' ? 7 : 0; if ((ks & 7) == 4 && b->sq[back + rf] == rk) found = rf; }
            else if (u == 'K') { for (int x = 7; x > (ks & 7); x--) if (b->sq[back + x] == rk) { found = x; break; } }
            else { for (int x = 0; x < (ks & 7); x++) if (b->sq[back + x] == rk) { found = x; break; } }
            if (found >= 0) b->rights[c] |= (uint8_t)(1u << found); }
        else if (u >= 'A' && u <= 'H') { int x = u - 'A'; if (b->sq[back + x] == rk && x != (ks & 7)) b->rights[c] |= (uint8_t)(1u << x); } }
    while (i < n && fen[i] == ' ') i++;
    if (i < n && fen[i] >= 'a' && fen[i] <= 'h' && i + 1 < n && fen[i + 1] >= '1' && fen[i + 1] <= '8') b->ep = (int8_t)((fen[i] - 'a') + 8 * (fen[i + 1] - '1'));
    /* the fields after: the clocks, and the checks given (+W+B) or still to give (W+B) */
    while (i < n && fen[i] != ' ') i++;
    while (i < n) { while (i < n && fen[i] == ' ') i++; size_t s = i; while (i < n && fen[i] != ' ') i++; size_t l = i - s; if (!l) break;
        const char *x = fen + s, *plus = memchr(x + 1, '+', l - 1); unsigned wv, bv;
        if (x[0] == '+' && plus && digits(x + 1, (size_t)(plus - x - 1), &wv) && digits(plus + 1, l - (size_t)(plus - x) - 1, &bv)) { b->checks[0] = (uint8_t)wv; b->checks[1] = (uint8_t)bv; }
        else if (x[0] != '+' && plus && digits(x, (size_t)(plus - x), &wv) && digits(plus + 1, l - (size_t)(plus - x) - 1, &bv) && law && law->checks) {
            b->checks[0] = (uint8_t)(wv < law->checks ? law->checks - wv : 0); b->checks[1] = (uint8_t)(bv < law->checks ? law->checks - bv : 0); } }
    if (!(law && law->drops)) b->promoted = 0;
    return 1;
}
static const LpChessLaw CHESS960 = { .name = "Chess960", .castles = 1, .c960 = 1 };
/* A FEN under Standard's laws, or Chess960's castling (c960). Returns 0 when it is no FEN. */
int board_fen(Bd *b, const char *fen, size_t n, int c960){ return board_law_fen(b, fen, n, c960 ? &CHESS960 : NULL); }
/* The castling mask of 27.1: the king's file its centre bit, the rooks' files it castles with on either side; file f
 * is bit 7 - f, so the mask in binary reads a to h. 0: it does not castle. */
unsigned castle_mask(const Bd *b, int c){
    if (!b->rights[c]) return 0; int ks = king_sq(b, c); unsigned m = 0;
    if (ks >= 0) m |= 0x80u >> (ks & 7); for (int f = 0; f < 8; f++) if (b->rights[c] & (1u << f)) m |= 0x80u >> f;
    return m;
}
/* Whether a pawn en passant capture is structurally possible on b->ep before full legal move generation:
 * checks that b->ep is empty, the double-pushed enemy pawn stands on the 5th/4th rank (or 3rd under first_double),
 * and at least one adjacent friendly pawn stands beside it on that rank. */
static int has_ep_pawn_candidate(const Bd *b){
    if (b->ep < 0 || b->ep >= 64 || b->sq[b->ep] != 0) return 0;
    int c = b->side, sg = c ? -1 : 1, dr = c ? -1 : 1;
    int ep_f = b->ep & 7, pawn_r = (b->ep >> 3) - dr;
    if (pawn_r < 0 || pawn_r >= 8) return 0;
    if (b->sq[pawn_r * 8 + ep_f] != -sg * PAWN) return 0;
    if (ep_f > 0 && b->sq[pawn_r * 8 + ep_f - 1] == sg * PAWN) return 1;
    if (ep_f < 7 && b->sq[pawn_r * 8 + ep_f + 1] == sg * PAWN) return 1;
    return 0;
}
/* The en passant square of the position: only where a pawn can take on it by a legal move (otherwise the same
 * position would have two identities). */
int ep_square(const Bd *b){
    if (!has_ep_pawn_candidate(b)) return -1;
    Mv m[LP_CHESS_MOVES]; int n = gen(b, m);
    for (int i = 0; i < n; i++) if (m[i].ep) return b->ep;
    return -1;
}
void lp_chess_extra(const Bd *b, LpChessExtra *x){
    memset(x, 0, sizeof *x); static const char order[] = "QRBNP";
    for (int c = 0; c < 2; c++) for (int i = 0; order[i]; i++) { int kind = (int)(strchr(PIECES, order[i]) - PIECES);
        for (int k = 0; k < b->hand[c][kind] && x->nhand < 64; k++) x->hand[x->nhand++] = (uint32_t)(c ? tolower((unsigned char)order[i]) : order[i]); }
    for (int s = 0; s < 64; s++) if ((b->promoted & bit(s)) && b->sq[s]) x->promoted[x->npromoted++] = (uint8_t)s;
    if (b->checks[0] || b->checks[1]) { char t[16]; int l = snprintf(t, sizeof t, "+%u+%u", b->checks[0], b->checks[1]); for (int i = 0; i < l; i++) x->checks[x->nchecks++] = (uint32_t)t[i]; }
}

/* ---- the laws: firmware/chess.firmware */
/* Read once: 0 not yet, 1 being read (another caller waits), 2 read. No platform lock, so this file needs only Native
 * and Tree-sitter wherever it is built (the Engine, its readers, the monorepo's core). */
static LpChessLaw LAWS[32]; static int NLAWS = 0, laws_state = 0; static char LDEFAULT[64] = "Standard";
static LpChessSearchPolicy LSEARCH = {
    .max_depth = 6,
    .quiesce_depth = 4,
    .max_nodes = 200000ULL,
    .max_wall_us = 250000ULL,
    .syzygy_pieces = 7,
    .book_weight = 100,
    .eval_scale = 0.0,
    .knn_k = 12,
    .frechet_weight = 100,
    .law_check_cp = 0,
    .law_goal_cp = 0,
    .law_race_cp = 0,
    .form_w = { 0 }
};
/* Every name a law goes by, as each source writes it (a PGN Variant tag, Lichess's API key, a UCI_Variant value), the
 * law's own name first: name i is the law at NAME_LAW[i]. */
static char NAMES[128][64]; static int NAME_LAW[128], NNAMES = 0;
static int name_add(const char *name, int law){
    if (NNAMES == 128) return 0;
    for (int i = 0; i < NNAMES; i++) if (!strcmp(NAMES[i], name)) return 0;           /* each name is one law's */
    snprintf(NAMES[NNAMES], sizeof NAMES[0], "%s", name); NAME_LAW[NNAMES++] = law; return 1;
}
/* The next word of a firmware line, "Two Words" quoted; 0 at its end. */
static int word(char **at, char *out, size_t cap){
    char *c = *at; while (*c == ' ' || *c == '\t') c++; if (!*c || *c == '\r' || *c == '\n') { *at = c; return 0; }
    char *e; if (*c == '"') { c++; e = strchr(c, '"'); if (!e) return 0; snprintf(out, cap, "%.*s", (int)(e - c), c); *at = e + 1; return 1; }
    e = c + strcspn(c, " \t\r\n"); snprintf(out, cap, "%.*s", (int)(e - c), c); *at = e; return 1;
}
static int square_word(const char *w){ return strlen(w) == 2 && w[0] >= 'a' && w[0] <= 'h' && w[1] >= '1' && w[1] <= '8'; }
int lp_chess_laws_load(const char *path){
    int expect = 0;
    if (!__atomic_compare_exchange_n(&laws_state, &expect, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&laws_state, __ATOMIC_ACQUIRE) != 2) ;
        return NLAWS; }
    FILE *f = path ? fopen(path, "r") : NULL; int n = 0;
    if (!f) { if (path) fprintf(stderr, "chess: %s: no laws (LAPLACE_CHESS_FIRMWARE names them): records are read under Standard and Chess960 alone\n", path);
        memset(LAWS, 0, sizeof LAWS[0] * 2); snprintf(LAWS[0].name, sizeof LAWS[0].name, "Standard"); LAWS[0].castles = 1; LAWS[1] = CHESS960;
        NLAWS = 2; name_add("Standard", 0); name_add("Chess960", 1); __atomic_store_n(&laws_state, 2, __ATOMIC_RELEASE); return NLAWS; }
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        char *h = strchr(line, '#'); if (h) *h = 0; char *c = line, w[128];
        if (!word(&c, w, sizeof w)) continue;
        if (!strcmp(w, "default")) { if (word(&c, w, sizeof w)) snprintf(LDEFAULT, sizeof LDEFAULT, "%s", w); continue; }
        if (!strcmp(w, "search")) {
            char k_[64], v_[64];
            while (word(&c, k_, sizeof k_)) {
                if (!word(&c, v_, sizeof v_)) break;
                char *e_ = NULL;
                if (!strcmp(k_, "depth")) { long x = strtol(v_, &e_, 10); if (!*e_ && x > 0) LSEARCH.max_depth = (int32_t)x; }
                else if (!strcmp(k_, "quiesce")) { long x = strtol(v_, &e_, 10); if (!*e_ && x >= 0) LSEARCH.quiesce_depth = (int32_t)x; }
                else if (!strcmp(k_, "nodes")) { unsigned long long x = strtoull(v_, &e_, 10); if (!*e_ && x > 0) LSEARCH.max_nodes = (uint64_t)x; }
                else if (!strcmp(k_, "wall_ms")) { unsigned long long x = strtoull(v_, &e_, 10); if (!*e_ && x > 0) LSEARCH.max_wall_us = (uint64_t)x * 1000ULL; }
                else if (!strcmp(k_, "wall_us")) { unsigned long long x = strtoull(v_, &e_, 10); if (!*e_ && x > 0) LSEARCH.max_wall_us = (uint64_t)x; }
                else if (!strcmp(k_, "syzygy")) { long x = strtol(v_, &e_, 10); if (!*e_ && x >= 0) LSEARCH.syzygy_pieces = (int32_t)x; }
                else if (!strcmp(k_, "book_weight")) { long x = strtol(v_, &e_, 10); if (!*e_ && x >= 0) LSEARCH.book_weight = (int32_t)x; }
                else if (!strcmp(k_, "eval_scale")) { double x = strtod(v_, &e_); if (!*e_ && x >= 0.0) LSEARCH.eval_scale = x; }
                else if (!strcmp(k_, "knn_k")) { long x = strtol(v_, &e_, 10); if (!*e_ && x >= 0) LSEARCH.knn_k = (int32_t)x; }
                else if (!strcmp(k_, "frechet_weight")) { long x = strtol(v_, &e_, 10); if (!*e_ && x >= 0) LSEARCH.frechet_weight = (int32_t)x; }
                else fprintf(stderr, "chess: %s: search: \"%s\" is not a search policy key\n", path, k_);
            }
            continue;
        }
        if (!strcmp(w, "eval")) {
            static const char *const FORM_KEYS[24] = {
                "has_q", "has_r", "has_b", "has_n", "has_p",
                "pair_bishops", "passed_pawn", "promo_threat", "giving_check",
                "fork", "pin", "skewer", "discovered_attack", "king_ring_attack",
                "hanging_piece", "back_rank_threat", "center_control",
                "open_file_rook", "seventh_rank_rook", "isolated_pawn",
                "doubled_pawn", "connected_rooks", "king_exposed", "material_ahead"
            };
            char k_[64], v_[64];
            while (word(&c, k_, sizeof k_)) {
                if (!word(&c, v_, sizeof v_)) break;
                char *e_ = NULL;
                long x = strtol(v_, &e_, 10);
                if (*e_) { fprintf(stderr, "chess: %s: eval: invalid integer \"%s\" for \"%s\"\n", path, v_, k_); continue; }
                if (!strcmp(k_, "law_check")) LSEARCH.law_check_cp = (int32_t)x;
                else if (!strcmp(k_, "law_goal")) LSEARCH.law_goal_cp = (int32_t)x;
                else if (!strcmp(k_, "law_race")) LSEARCH.law_race_cp = (int32_t)x;
                else {
                    int matched = 0;
                    for (int fi = 0; fi < 24; fi++) {
                        if (!strcmp(k_, FORM_KEYS[fi])) { LSEARCH.form_w[fi] = (int32_t)x; matched = 1; break; }
                    }
                    if (!matched) fprintf(stderr, "chess: %s: eval: \"%s\" is not an eval weight key\n", path, k_);
                }
            }
            continue;
        }
        if (!strcmp(w, "tier") || !strcmp(w, "verifier") || !strcmp(w, "shape") || !strcmp(w, "ooda") ||
            !strcmp(w, "require") || !strcmp(w, "forbid") || !strcmp(w, "for") || !strcmp(w, "k") ||
            !strcmp(w, "lambda") || !strcmp(w, "fan") || !strcmp(w, "hops") || !strcmp(w, "emit") ||
            !strcmp(w, "enough") || !strcmp(w, "rounds") || !strcmp(w, "breadth") || !strcmp(w, "walks") ||
            !strcmp(w, "steps") || !strcmp(w, "walkfan") || !strcmp(w, "nearest") || !strcmp(w, "restart") ||
            !strcmp(w, "sure") || !strcmp(w, "lift") || !strcmp(w, "tie") || !strcmp(w, "seed") ||
            !strcmp(w, "elect") || !strcmp(w, "multitier") || !strcmp(w, "combine") || !strcmp(w, "salience") ||
            !strcmp(w, "top") || !strcmp(w, "order") || !strcmp(w, "fact")) continue;
        if (strcmp(w, "variant")) { fprintf(stderr, "chess: %s: \"%s\" is not something the chess firmware says\n", path, w); continue; }
        if (n >= 32) { fprintf(stderr, "chess: %s: more than 32 variants\n", path); break; }
        LpChessLaw x; memset(&x, 0, sizeof x); x.castles = 1; int bad = 0; char also[16][64]; int nalso = 0;
        if (!word(&c, x.name, sizeof x.name)) continue;
        while (!bad && word(&c, w, sizeof w)) {
            char v[128] = "";
            if (!strcmp(w, "castling")) { if (!word(&c, v, sizeof v)) bad = 1; else if (!strcmp(v, "standard")) { x.castles = 1; x.c960 = 0; } else if (!strcmp(v, "chess960")) { x.castles = 1; x.c960 = 1; } else if (!strcmp(v, "none")) x.castles = 0; else bad = 1; }
            else if (!strcmp(w, "drops")) x.drops = 1;
            else if (!strcmp(w, "explodes")) x.explodes = 1;
            else if (!strcmp(w, "captures")) { if (!word(&c, v, sizeof v) || strcmp(v, "forced")) bad = 1; else x.forced = 1; }
            else if (!strcmp(w, "king")) { if (!word(&c, v, sizeof v)) bad = 1; else if (!strcmp(v, "unroyal")) x.unroyal = 1; else if (!strcmp(v, "promotes")) x.king_promotes = 1; else bad = 1; }
            else if (!strcmp(w, "pawns")) { char v2[32]; if (!word(&c, v, sizeof v) || !word(&c, v2, sizeof v2) || strcmp(v, "double") || strcmp(v2, "first")) bad = 1; else x.first_double = 1; }
            else if (!strcmp(w, "check")) { if (!word(&c, v, sizeof v) || strcmp(v, "forbidden")) bad = 1; else x.no_check = 1; }
            else if (!strcmp(w, "checks")) { unsigned k; if (!word(&c, v, sizeof v) || !digits(v, strlen(v), &k) || !k || k > 255) bad = 1; else x.checks = (uint8_t)k; }
            else if (!strcmp(w, "goal")) { char *back = c; int any = 0;
                while (word(&c, v, sizeof v)) { if (!strcmp(v, "answered")) { x.goal_answered = 1; back = c; continue; } if (!square_word(v)) { c = back; break; } x.goal |= bit((v[0] - 'a') + 8 * (v[1] - '1')); any = 1; back = c; }
                if (!any) bad = 1; }
            else if (!strcmp(w, "start")) { if (!word(&c, x.start, sizeof x.start)) bad = 1; }
            else if (!strcmp(w, "also")) { while (nalso < 16 && word(&c, also[nalso], sizeof also[0])) nalso++; if (!nalso) bad = 1; }
            else bad = 1; }
        if (bad) { fprintf(stderr, "chess: %s: variant %s: \"%s\" is not something a variant says\n", path, x.name, w); continue; }
        if (x.start[0]) { Bd t; if (!board_law_fen(&t, x.start, strlen(x.start), &x)) { fprintf(stderr, "chess: %s: variant %s: its start is no FEN\n", path, x.name); continue; } }
        if (!name_add(x.name, n)) { fprintf(stderr, "chess: %s: variant %s: its name is another law's\n", path, x.name); continue; }
        for (int k = 0; k < nalso; k++) if (!name_add(also[k], n)) fprintf(stderr, "chess: %s: variant %s: \"%s\" is another law's name\n", path, x.name, also[k]);
        LAWS[n++] = x; }
    fclose(f); NLAWS = n; __atomic_store_n(&laws_state, 2, __ATOMIC_RELEASE); return n;
}
static char abi_chess_firmware[4096];

void lp_chess_set_firmware_path(const char *path){
    if (path && *path) snprintf(abi_chess_firmware, sizeof abi_chess_firmware, "%s", path);
    else abi_chess_firmware[0] = 0;
    __atomic_store_n(&laws_state, 0, __ATOMIC_RELEASE);
}

const LpChessLaw *lp_chess_law_named(const char *v, size_t l){
    if (__atomic_load_n(&laws_state, __ATOMIC_ACQUIRE) != 2) {                       /* ABI override, then chess_firmware from config/env, else chess.firmware beside firmware */
        const os_config_t *cfg = os_config();
        const char *e = abi_chess_firmware[0] ? abi_chess_firmware : (cfg->chess_firmware[0] ? cfg->chess_firmware : NULL);
        const char *pf = cfg->firmware[0] ? cfg->firmware : NULL;
        char p[4300] = "";
        if (e && *e) snprintf(p, sizeof p, "%s", e);
        else if (pf && *pf) { snprintf(p, sizeof p, "%s", pf); char *s = strrchr(p, '/'), *b = strrchr(p, '\\'); if (b > s) s = b; if (s) snprintf(s + 1, sizeof p - (size_t)(s + 1 - p), "chess.firmware"); else p[0] = 0; }
        lp_chess_laws_load(p[0] ? p : NULL); }
    if (!v) { v = LDEFAULT; l = strlen(v); }
    for (int i = 0; i < NNAMES; i++) if (strlen(NAMES[i]) == l && !memcmp(NAMES[i], v, l)) return &LAWS[NAME_LAW[i]];
    return NULL;
}
const char *lp_chess_law_name(int i){ lp_chess_law_named(NULL, 0); return i >= 0 && i < NNAMES ? NAMES[i] : NULL; }
LpChessSearchPolicy lp_chess_search_policy(void){ lp_chess_law_named(NULL, 0); return LSEARCH; }
int lp_chess_is_standard_law(const LpChessLaw *law){
    if (!law) return 1;
    return law->castles && !law->c960 && !law->drops && !law->explodes &&
           !law->forced && !law->unroyal && !law->king_promotes &&
           !law->first_double && !law->no_check && !law->checks &&
           !law->goal && !law->start[0];
}

/* ---- chess as content: the IDs a client computes from tier 0 alone (Native's lp_id_*), and the same as Refs in the
 * node table when a file is read (compose) */
static void id_cp(uint32_t cp, lp_id *out){ lp_id_codepoint(cp, out); }
static void id_number(unsigned v, lp_id *out){ char d[16]; int l = snprintf(d, sizeof d, "%u", v); lp_id k[16]; for (int i = 0; i < l; i++) id_cp((uint32_t)d[i], &k[i]); lp_id_compose(k, (size_t)l, out); }
static void id_square(int s, lp_id *out){ lp_id k[2]; id_cp((uint32_t)('a' + (s & 7)), &k[0]); id_cp((uint32_t)('1' + (s >> 3)), &k[1]); lp_id_compose(k, 2, out); }
/* The parts of a position, each the same bytes compose() hashes (src/chess.c gives the layout). */
void lp_chess_id_square(int s, lp_id *out){ id_square(s, out); }
void lp_chess_id_number(unsigned v, lp_id *out){ id_number(v, out); }
void lp_chess_id_piece_square(int8_t p, int s, lp_id *out){ lp_id two[2]; id_cp(piece_cp(p), &two[0]); id_square(s, &two[1]); lp_id_compose(two, 2, out); }
void lp_chess_id_castling(unsigned white, unsigned black, lp_id *out){ lp_id two[2]; id_number(white, &two[0]); id_number(black, &two[1]); lp_id_compose(two, 2, out); }
void lp_chess_id_en_passant(int ep, lp_id *out){ if (ep >= 0) id_square(ep, out); else id_cp('-', out); }
void lp_chess_id_board(const Bd *b, lp_id *out){
    lp_id ps[64]; int n = 0;
    for (int s = 0; s < 64; s++) if (b->sq[s]) lp_chess_id_piece_square(b->sq[s], s, &ps[n++]);
    lp_id_compose(ps, (size_t)n, out);
}
/* A position's ID, computed here without the node table: flat [ps_0..ps_{k-1}, side, castling, ep (, extras)],
 * byte-identical to chess.c r_position() and ChessEngineIdentity.PositionId(). */
void id_position(const Bd *b, lp_id *out){
    lp_id part[70]; size_t n = 0;
    for (int s = 0; s < 64; s++) if (b->sq[s]) lp_chess_id_piece_square(b->sq[s], s, &part[n++]);
    id_cp(b->side ? 'b' : 'w', &part[n++]);
    lp_chess_id_castling(castle_mask(b, 0), castle_mask(b, 1), &part[n++]);
    lp_chess_id_en_passant(ep_square(b), &part[n++]);
    LpChessExtra x; lp_chess_extra(b, &x); lp_id k[64];
    if (x.nhand) { for (int i = 0; i < x.nhand; i++) id_cp(x.hand[i], &k[i]); lp_id_compose(k, (size_t)x.nhand, &part[n++]); }
    if (x.npromoted) { for (int i = 0; i < x.npromoted; i++) id_square(x.promoted[i], &k[i]); lp_id_compose(k, (size_t)x.npromoted, &part[n++]); }
    if (x.nchecks) { for (int i = 0; i < x.nchecks; i++) id_cp(x.checks[i], &k[i]); lp_id_compose(k, (size_t)x.nchecks, &part[n++]); }
    lp_id_compose(part, n, out);
}
/* A move's ID: [piece, from, to], [piece, from, to, promoted piece], or a drop [piece, @, to]. */
void id_move(const Bd *b, const Mv *m, lp_id *out){
    lp_id k[4]; int n = 3;
    if (m->drop) { id_cp(piece_cp((int8_t)(b->side ? -m->drop : m->drop)), &k[0]); id_cp('@', &k[1]); id_square(m->to, &k[2]); lp_id_compose(k, 3, out); return; }
    id_cp(piece_cp(b->sq[m->from]), &k[0]); id_square(m->from, &k[1]); id_square(m->to, &k[2]);
    if (m->promo) { id_cp(piece_cp((int8_t)(b->side ? -m->promo : m->promo)), &k[3]); n = 4; }
    lp_id_compose(k, (size_t)n, out);
}

/* Exact 4D position coordinate & tier from tier0.bin (matches chess.c r_position() bit-for-bit, zero DB round trips). */
static int g_chess_t0_state = 0;
static const lp_tier0_record *g_chess_t0 = NULL;
static lp_coord g_sq_coord[64];
static lp_coord g_ps_coord[13][64];
static lp_coord g_side_coord[2];
static lp_coord g_dash_coord;
static lp_coord g_digit_coord[10];

static int chess_cp_coord(const lp_tier0_record *t0, uint32_t cp, lp_coord *out){
    const lp_tier0_record *r = lp_tier0_at(t0, cp);
    if (!r) return 0;
    memcpy(out->m, r->m, sizeof out->m);
    return 1;
}

static int chess_t0_ensure(void){
    int st = __atomic_load_n(&g_chess_t0_state, __ATOMIC_ACQUIRE);
    if (st == 2) return g_chess_t0 != NULL;
    int expect = 0;
    if (!__atomic_compare_exchange_n(&g_chess_t0_state, &expect, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&g_chess_t0_state, __ATOMIC_ACQUIRE) != 2) ;
        return g_chess_t0 != NULL;
    }
    const lp_tier0_record *t0 = lp_tier0_map(NULL);
    if (t0) {
        int ok = chess_cp_coord(t0, 'w', &g_side_coord[0]) &&
                 chess_cp_coord(t0, 'b', &g_side_coord[1]) &&
                 chess_cp_coord(t0, '-', &g_dash_coord);
        for (int d = 0; d < 10 && ok; d++) ok = chess_cp_coord(t0, (uint32_t)('0' + d), &g_digit_coord[d]);
        for (int s = 0; s < 64 && ok; s++) {
            lp_coord two[2];
            ok = chess_cp_coord(t0, (uint32_t)('a' + (s & 7)), &two[0]) &&
                 chess_cp_coord(t0, (uint32_t)('1' + (s >> 3)), &two[1]);
            if (ok) lp_coord_centroid(two, 2, &g_sq_coord[s]);
        }
        for (int p = -6; p <= 6 && ok; p++) {
            if (!p) continue;
            lp_coord pc;
            ok = chess_cp_coord(t0, piece_cp((int8_t)p), &pc);
            for (int s = 0; s < 64 && ok; s++) {
                lp_coord two[2] = { pc, g_sq_coord[s] };
                lp_coord_centroid(two, 2, &g_ps_coord[p + 6][s]);
            }
        }
        if (ok) g_chess_t0 = t0;
    }
    __atomic_store_n(&g_chess_t0_state, 2, __ATOMIC_RELEASE);
    return g_chess_t0 != NULL;
}

static int g_var_tag_state = 0;
static lp_id g_law_var_ids[32];
static uint8_t g_law_var_valid[32];
static lp_id g_known_var_ids[64];
static int g_nknown_var_ids = 0;

static void known_var_id_add(const lp_id *id){
    for (int i = 0; i < g_nknown_var_ids; i++) if (lp_id_eq(&g_known_var_ids[i], id)) return;
    if (g_nknown_var_ids < 64) g_known_var_ids[g_nknown_var_ids++] = *id;
}

static int chess_var_tags_ensure(void){
    int st = __atomic_load_n(&g_var_tag_state, __ATOMIC_ACQUIRE);
    if (st == 2) return g_nknown_var_ids > 0;
    lp_chess_law_named(NULL, 0);
    if (!chess_t0_ensure()) return 0;
    int expect = 0;
    if (!__atomic_compare_exchange_n(&g_var_tag_state, &expect, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&g_var_tag_state, __ATOMIC_ACQUIRE) != 2) ;
        return g_nknown_var_ids > 0;
    }
    lp_text *tx = lp_text_new(g_chess_t0);
    if (tx) {
        for (int i = 0; i < NLAWS && i < 32; i++) {
            if (lp_chess_is_standard_law(&LAWS[i]) || !LAWS[i].name[0]) continue;
            if (lp_text_id(tx, LAWS[i].name, strlen(LAWS[i].name), &g_law_var_ids[i])) {
                g_law_var_valid[i] = 1;
                known_var_id_add(&g_law_var_ids[i]);
            }
        }
        static const char *const SHIPPED_VARIANTS[] = {
            "Chess960", "Crazyhouse", "King of the Hill", "Three-check",
            "Atomic", "Antichess", "Horde", "Racing Kings"
        };
        for (size_t i = 0; i < sizeof SHIPPED_VARIANTS / sizeof SHIPPED_VARIANTS[0]; i++) {
            lp_id vid;
            if (lp_text_id(tx, SHIPPED_VARIANTS[i], strlen(SHIPPED_VARIANTS[i]), &vid)) {
                known_var_id_add(&vid);
            }
        }
        lp_text_free(tx);
    }
    __atomic_store_n(&g_var_tag_state, 2, __ATOMIC_RELEASE);
    return g_nknown_var_ids > 0;
}

int lp_chess_variant_tag_id(const LpChessLaw *law, lp_id *out){
    if (!out) return 0;
    memset(out, 0, sizeof *out);
    if (!law || lp_chess_is_standard_law(law) || !law->name[0]) return 0;
    if (!chess_var_tags_ensure()) return 0;
    if (law >= &LAWS[0] && law < &LAWS[NLAWS]) {
        ptrdiff_t idx = law - &LAWS[0];
        if (idx >= 0 && idx < 32 && g_law_var_valid[idx]) {
            *out = g_law_var_ids[idx];
            return 1;
        }
    }
    for (int i = 0; i < NLAWS && i < 32; i++) {
        if (g_law_var_valid[i] && strcmp(LAWS[i].name, law->name) == 0) {
            *out = g_law_var_ids[i];
            return 1;
        }
    }
    lp_text *tx = lp_text_new(g_chess_t0);
    if (!tx) return 0;
    bool ok = lp_text_id(tx, law->name, strlen(law->name), out);
    lp_text_free(tx);
    return ok ? 1 : 0;
}

int lp_chess_is_variant_tag_id(const lp_id *id){
    if (!id || !chess_var_tags_ensure()) return 0;
    for (int i = 0; i < g_nknown_var_ids; i++) {
        if (lp_id_eq(&g_known_var_ids[i], id)) return 1;
    }
    return 0;
}

static void coord_number(unsigned v, lp_coord *out, int16_t *tier){
    char d[16];
    int l = snprintf(d, sizeof d, "%u", v);
    if (l <= 1) {
        *out = g_digit_coord[l == 1 ? (d[0] - '0') : 0];
        *tier = 0;
        return;
    }
    lp_coord k[16];
    for (int i = 0; i < l; i++) k[i] = g_digit_coord[d[i] - '0'];
    lp_coord_centroid(k, (size_t)l, out);
    *tier = 1;
}

int lp_chess_coord_position(const Bd *b, lp_coord *out_coord, int16_t *out_tier){
    if (!b || !out_coord || !chess_t0_ensure()) return 0;
    lp_coord full[70];
    int16_t tiers[70];
    size_t np = 0;

    for (int s = 0; s < 64; s++) {
        int8_t p = b->sq[s];
        if (!p) continue;
        int pi = p + 6;
        if (pi >= 0 && pi < 13) {
            full[np] = g_ps_coord[pi][s];
            tiers[np++] = 2;
        }
    }

    full[np] = g_side_coord[b->side ? 1 : 0];
    tiers[np++] = 0;

    lp_coord c_wm, c_bm;
    int16_t t_wm = 0, t_bm = 0;
    coord_number(castle_mask(b, 0), &c_wm, &t_wm);
    coord_number(castle_mask(b, 1), &c_bm, &t_bm);
    lp_coord cm[2] = { c_wm, c_bm };
    lp_coord_centroid(cm, 2, &full[np]);
    tiers[np++] = (int16_t)((t_wm > t_bm ? t_wm : t_bm) + 1);

    int ep = ep_square(b);
    if (ep >= 0) { full[np] = g_sq_coord[ep]; tiers[np++] = 1; }
    else { full[np] = g_dash_coord; tiers[np++] = 0; }

    LpChessExtra x;
    lp_chess_extra(b, &x);
    if (x.nhand) {
        lp_coord_sum hs = { { 0, 0, 0, 0 }, 0 };
        for (int i = 0; i < x.nhand; i++) {
            lp_coord cc;
            if (chess_cp_coord(g_chess_t0, x.hand[i], &cc)) lp_coord_add(&hs, cc.m);
        }
        lp_coord_mean(&hs, &full[np]);
        tiers[np++] = (x.nhand == 1) ? 0 : 1;
    }
    if (x.npromoted) {
        lp_coord_sum ps = { { 0, 0, 0, 0 }, 0 };
        for (int i = 0; i < x.npromoted; i++) lp_coord_add(&ps, g_sq_coord[x.promoted[i]].m);
        lp_coord_mean(&ps, &full[np]);
        tiers[np++] = (x.npromoted == 1) ? 1 : 2;
    }
    if (x.nchecks) {
        lp_coord_sum cs = { { 0, 0, 0, 0 }, 0 };
        for (int i = 0; i < x.nchecks; i++) {
            lp_coord cc;
            if (chess_cp_coord(g_chess_t0, x.checks[i], &cc)) lp_coord_add(&cs, cc.m);
        }
        lp_coord_mean(&cs, &full[np]);
        tiers[np++] = (x.nchecks == 1) ? 0 : 1;
    }

    lp_coord_centroid(full, np, out_coord);
    if (out_tier) {
        int16_t mx = 0;
        for (size_t i = 0; i < np; i++) if (tiers[i] > mx) mx = tiers[i];
        *out_tier = (int16_t)(mx + 1);
    }
    return 1;
}

size_t lp_chess_fen_of(const Bd *b, char *out){
    char *o = out;
    for (int r = 7; r >= 0; r--) { int empty = 0;
        for (int f = 0; f < 8; f++) { int8_t p = b->sq[r * 8 + f]; if (!p) { empty++; continue; } if (empty) *o++ = (char)('0' + empty); empty = 0; *o++ = (char)piece_cp(p); if (b->promoted & bit(r * 8 + f)) *o++ = '~'; }
        if (empty) *o++ = (char)('0' + empty); if (r) *o++ = '/'; }
    if (b->law && b->law->drops) { LpChessExtra x; lp_chess_extra(b, &x); *o++ = '['; for (int i = 0; i < x.nhand; i++) *o++ = (char)x.hand[i]; *o++ = ']'; }
    *o++ = ' '; *o++ = b->side ? 'b' : 'w'; *o++ = ' '; char *rights = o;
    for (int c = 0; c < 2; c++) { int ks = king_sq(b, c);                     /* K Q where Standard's rooks castle, else the rook's file (Shredder-FEN) */
        for (int f = 7; f >= 0; f--) { if (!(b->rights[c] & (1u << f))) continue;
            char letter = ks >= 0 && (ks & 7) == 4 && (f == 7 || f == 0) ? (f == 7 ? 'K' : 'Q') : (char)('A' + f);
            *o++ = c ? (char)tolower((unsigned char)letter) : letter; } }
    if (o == rights) *o++ = '-';
    *o++ = ' '; int ep = ep_square(b);
    if (ep >= 0) { *o++ = (char)('a' + (ep & 7)); *o++ = (char)('1' + (ep >> 3)); } else *o++ = '-';
    *o = 0; return (size_t)(o - out);
}

/* ---- for readers */
int lp_chess_successors(const char *fen, size_t n, lp_id *position, LpChessSuccessor *out, int cap){
    Bd b; if (!fen || !board_fen(&b, fen, n, 0) || king_sq(&b, 0) < 0 || king_sq(&b, 1) < 0) return -1;
    if (position) id_position(&b, position);
    Mv all[LP_CHESS_MOVES]; int na = gen(&b, all), k = 0;
    for (int i = 0; i < na && k < cap; i++, k++) { san_of(&b, &all[i], all, na, 1, out[k].san); out[k].zeroing = (uint8_t)(!all[i].castle && (b.sq[all[i].to] || all[i].ep || abs(b.sq[all[i].from]) == PAWN)); Bd t = b; make(&t, &all[i]); id_position(&t, &out[k].position); }
    return k;
}
int lp_chess_fen_position(const char *fen, size_t n, lp_id *out){
    Bd b; if (!fen || !board_fen(&b, fen, n, 0) || king_sq(&b, 0) < 0 || king_sq(&b, 1) < 0) return 0;
    id_position(&b, out); return 1;
}
int lp_chess_find_transition(const Bd *before, const lp_id *next_pos, Mv *all_out, int *nall_out){
    int na = gen(before, all_out);
    if (nall_out) *nall_out = na;
    for (int i = 0; i < na; i++) {
        Bd t = *before;
        make(&t, &all_out[i]);
        lp_id id;
        id_position(&t, &id);
        if (lp_id_eq(&id, next_pos)) return i;
    }
    return -1;
}
/* The main line of the first game the text holds: its tag pairs (FEN, Variant) and its SAN in order. The grammar's own
 * symbols are found by name in the language given, as chess.c's recipe finds them; nothing here scans the bytes. */
static size_t pgn_replay(const void *ts_language, const char *text, size_t n, lp_id *positions, size_t cap, lp_id *line, Bd *end){
    const TSLanguage *language = ts_language; if (!language || !text || !cap || n > UINT32_MAX) return 0;
    TSSymbol game = ts_language_symbol_for_name(language, "game", 4, true), tag = ts_language_symbol_for_name(language, "tag_pair", 8, true),
             san = ts_language_symbol_for_name(language, "san", 3, true);
    TSFieldId name = ts_language_field_id_for_name(language, "name", 4), value = ts_language_field_id_for_name(language, "value", 5);
    if (!san) return 0;
    TSParser *parser = ts_parser_new(); if (!parser) return 0;
    if (!ts_parser_set_language(parser, language)) { ts_parser_delete(parser); return 0; }
    TSTree *tree = ts_parser_parse_string(parser, NULL, text, (uint32_t)n); ts_parser_delete(parser); if (!tree) return 0;
    TSNode root = ts_tree_root_node(tree), node = root; size_t written = 0;
    if (ts_node_has_error(root)) goto done;
    if (game) for (uint32_t i = 0; i < ts_node_named_child_count(root); i++) { TSNode c = ts_node_named_child(root, i); if (ts_node_symbol(c) == game) { node = c; break; } }
    Bd b; const char *fen = NULL, *variant = NULL; size_t fl = 0, vl = 0;
    for (uint32_t i = 0; tag && i < ts_node_named_child_count(node); i++) { TSNode c = ts_node_named_child(node, i); if (ts_node_symbol(c) != tag) continue;
        TSNode nm = ts_node_child_by_field_id(c, name), v = ts_node_child_by_field_id(c, value); if (ts_node_is_null(nm) || ts_node_is_null(v)) goto done;
        const char *k = text + ts_node_start_byte(nm); size_t kl = ts_node_end_byte(nm) - ts_node_start_byte(nm);
        const char *vv = text + ts_node_start_byte(v) + 1; size_t vn = ts_node_end_byte(v) - ts_node_start_byte(v); vn = vn >= 2 ? vn - 2 : 0;     /* the tag's string, its quotes off */
        if (kl == 3 && !memcmp(k, "FEN", 3)) { fen = vv; fl = vn; }
        else if (kl == 7 && !memcmp(k, "Variant", 7)) { variant = vv; vl = vn; } }
    const LpChessLaw *law = lp_chess_law_named(variant, vl); if (!law) goto done;
    if (fen ? !board_law_fen(&b, fen, fl, law) : !board_law_start(&b, law)) goto done;
    id_position(&b, &positions[0]); written = 1;
    for (uint32_t i = 0; i < ts_node_named_child_count(node) && written < cap; i++) { TSNode c = ts_node_named_child(node, i); if (ts_node_symbol(c) != san) continue;
        Mv all[LP_CHESS_MOVES]; int na = gen(&b, all);
        int k = san_match(&b, text + ts_node_start_byte(c), ts_node_end_byte(c) - ts_node_start_byte(c), all, na);
        if (k < 0) { written = 0; break; }
        make(&b, &all[k]); id_position(&b, &positions[written++]); }
    if (written && line) lp_id_compose(positions, written, line);
    if (written && end) *end = b;
done:
    ts_tree_delete(tree); return written;
}
size_t lp_chess_pgn_positions(const void *ts_language, const char *text, size_t n, lp_id *positions, size_t cap, lp_id *line){ return pgn_replay(ts_language, text, n, positions, cap, line, NULL); }
size_t lp_chess_pgn_end(const void *ts_language, const char *text, size_t n, lp_id *positions, size_t cap, Bd *end){ return pgn_replay(ts_language, text, n, positions, cap, NULL, end); }

/* ---- Governed 256-bit chess structural form mask (manifest/banks.tsv Word 1: bits 64..127)
 * Pure geometric/structural predicates: zero centipawn weights or classical evaluation tables. */
static inline int piece_tier_order(int kind){
    /* Structural piece hierarchy for tactical ray/fork predicates: P < N == B < R < Q < K. */
    switch (kind) {
        case PAWN:   return 1;
        case KNIGHT: return 2;
        case BISHOP: return 2;
        case ROOK:   return 3;
        case QUEEN:  return 4;
        case KING:   return 5;
        default:     return 0;
    }
}

static uint64_t piece_attacks_from(const Bd *b, int s){
    int8_t p = b->sq[s]; if (!p) return 0;
    int c = colour_of(p), a = abs(p), f = s & 7, r = s >> 3;
    uint64_t atk = 0;
    if (a == PAWN) {
        int dr = c ? -1 : 1;
        for (int df = -1; df <= 1; df += 2)
            if (on(f + df, r + dr)) atk |= bit((r + dr) * 8 + f + df);
    } else if (a == KNIGHT || a == KING) {
        const int (*d)[2] = a == KNIGHT ? KN : KG;
        for (int i = 0; i < 8; i++) {
            int ff = f + d[i][0], rr = r + d[i][1];
            if (on(ff, rr)) atk |= bit(rr * 8 + ff);
        }
    } else {
        for (int k = 0; k < 2; k++) {
            if ((k == 0 && a == ROOK) || (k == 1 && a == BISHOP)) continue;
            const int (*d)[2] = k ? ORTH : DIAG;
            for (int i = 0; i < 4; i++) {
                for (int ff = f + d[i][0], rr = r + d[i][1]; on(ff, rr); ff += d[i][0], rr += d[i][1]) {
                    int sq = rr * 8 + ff;
                    atk |= bit(sq);
                    if (b->sq[sq]) break;
                }
            }
        }
    }
    return atk;
}

lp_mask256 lp_chess_board_form_mask(const Bd *b){
    lp_mask256 m;
    memset(&m, 0, sizeof m);
    if (!b) return m;

    int counts[2][7];
    memset(counts, 0, sizeof counts);
    int total_pieces = 0;
    int bishop_colors[2] = {0, 0}; /* bit 0 = dark (f+r even), bit 1 = light (f+r odd) */
    int pawn_files[2][8];
    memset(pawn_files, 0, sizeof pawn_files);
    uint64_t attacks_by[2] = {0, 0};

    for (int s = 0; s < 64; s++) {
        int8_t p = b->sq[s];
        if (!p) continue;
        int c = colour_of(p), a = abs(p), f = s & 7, r = s >> 3;
        counts[c][a]++;
        total_pieces++;
        if (a == BISHOP) bishop_colors[c] |= 1 << ((f + r) & 1);
        if (a == PAWN) pawn_files[c][f]++;
        attacks_by[c] |= piece_attacks_from(b, s);
    }

    /* 1. chess_phase (enum, 3 bits @ 64: slot + 1) */
    uint64_t phase_slot = 0; /* 0=opening, 1=middlegame, 2=endgame, 3=syzygy_7, 4=syzygy_5, 5=endgame_pawn, 6=endgame_minor */
    int non_pawn_all = counts[0][QUEEN] + counts[0][ROOK] + counts[0][BISHOP] + counts[0][KNIGHT] +
                       counts[1][QUEEN] + counts[1][ROOK] + counts[1][BISHOP] + counts[1][KNIGHT];
    int majors_all = counts[0][QUEEN] + counts[0][ROOK] + counts[1][QUEEN] + counts[1][ROOK];
    if (total_pieces <= 5) phase_slot = 4;      /* syzygy_5 */
    else if (total_pieces <= 7) phase_slot = 3; /* syzygy_7 */
    else if (total_pieces >= 28) phase_slot = 0; /* opening */
    else if (total_pieces >= 13) phase_slot = 1; /* middlegame */
    else if (non_pawn_all == 0) phase_slot = 5;  /* endgame_pawn */
    else if (majors_all == 0) phase_slot = 6;    /* endgame_minor */
    else phase_slot = 2;                         /* endgame */
    m.w[1] |= ((phase_slot + 1u) & 7u) << 0;     /* offset 64 -> word 1 bit 0 */

    /* 2. chess_state (flags, 13 bits @ 67..79 -> word 1 bits 3..15) */
    uint64_t st = 0;
    int w_chk = in_check(b, 0), b_chk = in_check(b, 1);
    if (b->side == 0) st |= 1ull << 0; /* white_to_move */
    else              st |= 1ull << 1; /* black_to_move */
    if (w_chk) st |= 1ull << 2;        /* white_in_check */
    if (b_chk) st |= 1ull << 3;        /* black_in_check */

    Mv all_moves[LP_CHESS_MOVES];
    int n_legal = gen(b, all_moves);
    if (n_legal == 0 && !ended(b)) {
        if (b->side == 0 ? w_chk : b_chk) st |= 1ull << 4; /* checkmate */
        else                              st |= 1ull << 5; /* stalemate */
    }

    int wks = king_sq(b, 0), bks = king_sq(b, 1);
    if (wks >= 0 && b->rights[0]) {
        int kf = wks & 7;
        for (int rf = 0; rf < 8; rf++) if (b->rights[0] & (1u << rf)) {
            if (rf > kf) st |= 1ull << 6; /* white_castles_k */
            if (rf < kf) st |= 1ull << 7; /* white_castles_q */
        }
    }
    if (bks >= 0 && b->rights[1]) {
        int kf = bks & 7;
        for (int rf = 0; rf < 8; rf++) if (b->rights[1] & (1u << rf)) {
            if (rf > kf) st |= 1ull << 8; /* black_castles_k */
            if (rf < kf) st |= 1ull << 9; /* black_castles_q */
        }
    }
    if (lp_chess_ep_square(b) >= 0) st |= 1ull << 10; /* en_passant */
    if (counts[0][QUEEN] > 0 || counts[1][QUEEN] > 0) st |= 1ull << 11; /* has_queens */
    if ((bishop_colors[0] == 1 && bishop_colors[1] == 2) ||
        (bishop_colors[0] == 2 && bishop_colors[1] == 1))
        st |= 1ull << 12; /* opposite_bishops */
    m.w[1] |= st << 3; /* offset 67 -> word 1 bit 3 */

    /* 3. Symmetric chess_white (24 bits @ 80 -> word 1 bits 16..39) and chess_black (24 bits @ 104 -> word 1 bits 40..63) */
    static const int CENTER_SQ[4] = { 27, 28, 35, 36 }; /* d4, e4, d5, e5 */
    for (int c = 0; c < 2; c++) {
        uint64_t fbits = 0;
        int opp = !c;
        int my_ks = c ? bks : wks;
        int opp_ks = c ? wks : bks;

        if (counts[c][QUEEN]  > 0) fbits |= 1ull << 0; /* has_q */
        if (counts[c][ROOK]   > 0) fbits |= 1ull << 1; /* has_r */
        if (counts[c][BISHOP] > 0) fbits |= 1ull << 2; /* has_b */
        if (counts[c][KNIGHT] > 0) fbits |= 1ull << 3; /* has_n */
        if (counts[c][PAWN]   > 0) fbits |= 1ull << 4; /* has_p */
        if (bishop_colors[c] == 3) fbits |= 1ull << 5; /* pair_bishops */
        if (opp == 0 ? w_chk : b_chk) fbits |= 1ull << 8; /* giving_check */

        /* Pawn structure: passed, promo_threat, isolated, doubled */
        for (int f = 0; f < 8; f++) {
            if (pawn_files[c][f] >= 2) fbits |= 1ull << 20; /* doubled_pawn */
            if (pawn_files[c][f] > 0) {
                int adj = (f > 0 ? pawn_files[c][f - 1] : 0) + (f < 7 ? pawn_files[c][f + 1] : 0);
                if (adj == 0) fbits |= 1ull << 19; /* isolated_pawn */
            }
        }
        int seventh_rank = c ? 1 : 6;
        int rook_sqs[10]; int n_rooks = 0;

        for (int s = 0; s < 64; s++) {
            int8_t p = b->sq[s];
            if (!p || colour_of(p) != c) continue;
            int a = abs(p), f = s & 7, r = s >> 3;

            if (a == PAWN) {
                if (r == seventh_rank) fbits |= 1ull << 7; /* promo_threat */
                int blocked_by_enemy_pawn = 0;
                int dr = c ? -1 : 1;
                for (int rr = r + dr; rr >= 0 && rr < 8 && !blocked_by_enemy_pawn; rr += dr) {
                    for (int df = -1; df <= 1; df++) {
                        if (!on(f + df, rr)) continue;
                        int8_t q = b->sq[rr * 8 + f + df];
                        if (q && colour_of(q) == opp && abs(q) == PAWN) { blocked_by_enemy_pawn = 1; break; }
                    }
                }
                if (!blocked_by_enemy_pawn) fbits |= 1ull << 6; /* passed_pawn */
            }

            if (a == ROOK) {
                if (n_rooks < 10) rook_sqs[n_rooks++] = s;
                if (pawn_files[0][f] == 0 && pawn_files[1][f] == 0) fbits |= 1ull << 17; /* open_file_rook */
                if (r == seventh_rank) fbits |= 1ull << 18; /* seventh_rank_rook */
            }

            /* hanging_piece: non-king piece attacked by opponent and not defended by own side */
            if (a != KING && (attacks_by[opp] & bit(s)) && !(attacks_by[c] & bit(s)))
                fbits |= 1ull << 14;

            /* fork: single piece attacking >= 2 valuable/undefended enemy targets */
            uint64_t patk = piece_attacks_from(b, s);
            int my_ord = piece_tier_order(a);
            int fork_targets = 0;
            uint64_t tmp = patk;
            while (tmp) {
                int t = __builtin_ctzll(tmp); tmp &= tmp - 1;
                int8_t q = b->sq[t];
                if (!q || colour_of(q) != opp) continue;
                int qa = abs(q);
                int q_ord = piece_tier_order(qa);
                int undefended = !(attacks_by[opp] & bit(t));
                if (qa == KING || q_ord > my_ord || (qa != PAWN && undefended))
                    fork_targets++;
            }
            if (fork_targets >= 2) fbits |= 1ull << 9; /* fork */

            /* Sliding ray predicates: pin, skewer, discovered_attack */
            if (a == BISHOP || a == ROOK || a == QUEEN) {
                for (int k = 0; k < 2; k++) {
                    if ((k == 0 && a == ROOK) || (k == 1 && a == BISHOP)) continue;
                    const int (*d)[2] = k ? ORTH : DIAG;
                    for (int i = 0; i < 4; i++) {
                        int first_sq = -1, second_sq = -1;
                        for (int ff = f + d[i][0], rr = r + d[i][1]; on(ff, rr); ff += d[i][0], rr += d[i][1]) {
                            int sq = rr * 8 + ff;
                            if (!b->sq[sq]) continue;
                            if (first_sq < 0) first_sq = sq;
                            else { second_sq = sq; break; }
                        }
                        if (first_sq < 0 || second_sq < 0) continue;
                        int8_t p1 = b->sq[first_sq], p2 = b->sq[second_sq];
                        int c1 = colour_of(p1), c2 = colour_of(p2);
                        int o1 = piece_tier_order(abs(p1)), o2 = piece_tier_order(abs(p2));
                        if (c1 == opp && c2 == opp) {
                            if (o2 > o1) fbits |= 1ull << 10; /* pin: enemy piece shields higher-order enemy piece/king */
                            else if (o1 >= 3 && o2 >= 2 && o1 >= o2) fbits |= 1ull << 11; /* skewer: K/Q/R shields non-pawn */
                        } else if (c1 == c && c2 == opp) {
                            if (abs(p2) == KING || o2 >= 3 || (abs(p2) != PAWN && !(attacks_by[opp] & bit(second_sq))))
                                fbits |= 1ull << 12; /* discovered_attack */
                        }
                    }
                }
            }
        }

        /* connected_rooks */
        for (int i = 0; i < n_rooks; i++) {
            for (int j = i + 1; j < n_rooks; j++) {
                int s1 = rook_sqs[i], s2 = rook_sqs[j];
                int f1 = s1 & 7, r1 = s1 >> 3, f2 = s2 & 7, r2 = s2 >> 3;
                if (f1 != f2 && r1 != r2) continue;
                int df = (f2 > f1) - (f2 < f1), dr = (r2 > r1) - (r2 < r1);
                int clear = 1;
                for (int ff = f1 + df, rr = r1 + dr; ff != f2 || rr != r2; ff += df, rr += dr)
                    if (b->sq[rr * 8 + ff]) { clear = 0; break; }
                if (clear) fbits |= 1ull << 21;
            }
        }

        /* king_ring_attack & back_rank_threat against opponent king */
        if (opp_ks >= 0) {
            int okf = opp_ks & 7, okr = opp_ks >> 3;
            int ring_atk = 0;
            for (int i = 0; i < 8; i++) {
                int ff = okf + KG[i][0], rr = okr + KG[i][1];
                if (on(ff, rr) && (attacks_by[c] & bit(rr * 8 + ff))) ring_atk++;
            }
            if (ring_atk >= 2) fbits |= 1ull << 13; /* king_ring_attack */

            int opp_back = opp ? 7 : 0;
            int opp_fwd  = opp ? 6 : 1;
            uint64_t opp_back_mask = 0xFFull << (opp_back * 8);
            if (okr == opp_back && (counts[c][ROOK] > 0 || counts[c][QUEEN] > 0) &&
                (b->rights[opp] == 0 || (attacks_by[c] & opp_back_mask) != 0)) {
                int trapped = 1;
                for (int df = -1; df <= 1; df++) {
                    if (!on(okf + df, opp_fwd)) continue;
                    int8_t q = b->sq[opp_fwd * 8 + okf + df];
                    if (!q || colour_of(q) != opp) { trapped = 0; break; }
                }
                if (trapped) fbits |= 1ull << 15; /* back_rank_threat */
            }
        }

        /* center_control: occupy or attack >= 3 of {d4,e4,d5,e5} */
        int ctrl = 0;
        for (int i = 0; i < 4; i++) {
            int sq = CENTER_SQ[i];
            if ((attacks_by[c] & bit(sq)) || (b->sq[sq] && colour_of(b->sq[sq]) == c)) ctrl++;
        }
        if (ctrl >= 3) fbits |= 1ull << 16; /* center_control */

        /* king_exposed: <= 1 friendly pawn shield in front of king with enemy majors on board */
        if (my_ks >= 0 && (counts[opp][QUEEN] > 0 || counts[opp][ROOK] > 0)) {
            int mkf = my_ks & 7, mkr = my_ks >> 3;
            int fwd = c ? -1 : 1;
            int shield = 0;
            for (int df = -1; df <= 1; df++) {
                int ff = mkf + df, rr = mkr + fwd;
                if (on(ff, rr)) {
                    int8_t q = b->sq[rr * 8 + ff];
                    if (q && colour_of(q) == c && abs(q) == PAWN) shield++;
                }
            }
            if (shield <= 1 && pawn_files[c][mkf] == 0) fbits |= 1ull << 22; /* king_exposed */
        }

        /* material_ahead: pure structural piece-count comparison (zero centipawn weights) */
        int my_non_pawn  = counts[c][QUEEN] + counts[c][ROOK] + counts[c][BISHOP] + counts[c][KNIGHT];
        int opp_non_pawn = counts[opp][QUEEN] + counts[opp][ROOK] + counts[opp][BISHOP] + counts[opp][KNIGHT];
        int my_majors    = counts[c][QUEEN] + counts[c][ROOK];
        int opp_majors   = counts[opp][QUEEN] + counts[opp][ROOK];
        if (my_non_pawn > opp_non_pawn ||
            (my_non_pawn == opp_non_pawn && my_majors > opp_majors) ||
            (my_non_pawn == opp_non_pawn && my_majors == opp_majors && counts[c][QUEEN] > counts[opp][QUEEN]) ||
            (my_non_pawn == opp_non_pawn && my_majors == opp_majors && counts[c][QUEEN] == counts[opp][QUEEN] && counts[c][PAWN] > counts[opp][PAWN]))
            fbits |= 1ull << 23; /* material_ahead */

        m.w[1] |= fbits << (c ? 40u : 16u);
    }

    return m;
}

size_t lp_chess_form_mask_describe(const lp_mask256 *m, char *out, size_t cap){
    if (!out || !cap) return 0;
    out[0] = 0;
    if (!m) return 0;
    static const char *const PHASE[] = {
        "none", "opening", "middlegame", "endgame", "syzygy_7", "syzygy_5", "endgame_pawn", "endgame_minor"
    };
    static const char *const STATE[13] = {
        "white_to_move", "black_to_move", "white_in_check", "black_in_check",
        "checkmate", "stalemate", "white_castles_k", "white_castles_q",
        "black_castles_k", "black_castles_q", "en_passant", "has_queens", "opposite_bishops"
    };
    static const char *const SIDE_FLAG[24] = {
        "has_q", "has_r", "has_b", "has_n", "has_p", "pair_bishops",
        "passed_pawn", "promo_threat", "giving_check", "fork", "pin", "skewer",
        "discovered_attack", "king_ring_attack", "hanging_piece", "back_rank_threat",
        "center_control", "open_file_rook", "seventh_rank_rook", "isolated_pawn",
        "doubled_pawn", "connected_rooks", "king_exposed", "material_ahead"
    };
    size_t pos = 0;
    uint64_t w1 = m->w[1];
    unsigned ph = (unsigned)(w1 & 7u);
    if (ph > 0 && ph < 8) pos += (size_t)snprintf(out + pos, pos < cap ? cap - pos : 0, "phase=%s", PHASE[ph]);
    for (int i = 0; i < 13; i++) if ((w1 >> (3 + i)) & 1ull)
        pos += (size_t)snprintf(out + pos, pos < cap ? cap - pos : 0, "%s%s", pos ? " " : "", STATE[i]);
    for (int i = 0; i < 24; i++) if ((w1 >> (16 + i)) & 1ull)
        pos += (size_t)snprintf(out + pos, pos < cap ? cap - pos : 0, "%sw_%s", pos ? " " : "", SIDE_FLAG[i]);
    for (int i = 0; i < 24; i++) if ((w1 >> (40 + i)) & 1ull)
        pos += (size_t)snprintf(out + pos, pos < cap ? cap - pos : 0, "%sb_%s", pos ? " " : "", SIDE_FLAG[i]);
    return pos;
}
