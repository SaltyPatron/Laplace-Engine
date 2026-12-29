#include "chess_rules.h"
#include "laplace/tier0.h"
#include "laplace/os.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tree_sitter/api.h>

extern LpChessLaw lp_chess_laws[32];
extern int lp_chess_nlaws;
extern int lp_chess_ended(const Bd *b);
#define LAWS lp_chess_laws
#define NLAWS lp_chess_nlaws
#define ended lp_chess_ended

static const int KN[8][2] = { {1,2},{2,1},{2,-1},{1,-2},{-1,-2},{-2,-1},{-2,1},{-1,2} };
static const int KG[8][2] = { {1,0},{1,1},{0,1},{-1,1},{-1,0},{-1,-1},{0,-1},{1,-1} };
static const int DIAG[4][2] = { {1,1},{1,-1},{-1,1},{-1,-1} };
static const int ORTH[4][2] = { {1,0},{-1,0},{0,1},{0,-1} };
static inline int on(int f, int r){ return f >= 0 && f < 8 && r >= 0 && r < 8; }
static inline uint64_t bit(int s){ return (uint64_t)1 << s; }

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

int lp_chess_variant_tags(const lp_id **tags){
    if (!chess_var_tags_ensure()) return 0;
    *tags=g_known_var_ids;
    return g_nknown_var_ids;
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
static size_t pgn_replay(const void *ts_language, const char *text, size_t n, lp_id *positions, Bd *boards, size_t cap, lp_id *line, Bd *end){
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
    id_position(&b, &positions[0]); if (boards) boards[0] = b; written = 1;
    for (uint32_t i = 0; i < ts_node_named_child_count(node) && written < cap; i++) { TSNode c = ts_node_named_child(node, i); if (ts_node_symbol(c) != san) continue;
        Mv all[LP_CHESS_MOVES]; int na = gen(&b, all);
        int k = san_match(&b, text + ts_node_start_byte(c), ts_node_end_byte(c) - ts_node_start_byte(c), all, na);
        if (k < 0) { written = 0; break; }
        make(&b, &all[k]); if (boards) boards[written] = b; id_position(&b, &positions[written++]); }
    if (written && line) lp_id_compose(positions, written, line);
    if (written && end) *end = b;
done:
    ts_tree_delete(tree); return written;
}
size_t lp_chess_pgn_positions(const void *ts_language, const char *text, size_t n, lp_id *positions, size_t cap, lp_id *line){ return pgn_replay(ts_language, text, n, positions, NULL, cap, line, NULL); }
size_t lp_chess_pgn_boards(const void *ts_language, const char *text, size_t n, lp_id *positions, Bd *boards, size_t cap, lp_id *line){ return pgn_replay(ts_language, text, n, positions, boards, cap, line, NULL); }
size_t lp_chess_pgn_end(const void *ts_language, const char *text, size_t n, lp_id *positions, size_t cap, Bd *end){ return pgn_replay(ts_language, text, n, positions, NULL, cap, NULL, end); }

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
