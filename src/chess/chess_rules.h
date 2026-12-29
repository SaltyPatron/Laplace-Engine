/* Chess's rules and its content identities, with nothing of the node table, a recipe or a database (chess_rules.c):
 * the board, its legal moves, SAN, FEN, and the IDs a position, a move and a line are (src/chess.c gives the layout).
 * The ingest (chess.c), the read edge (chess_pgn.c) and every reader that links laplace_engine_reader (Laplace-MCP)
 * use this one implementation, so a position named anywhere has the ID its ingest gave it. */
#ifndef LAPLACE_CHESS_RULES_H
#define LAPLACE_CHESS_RULES_H

#include "laplace/laplace.h"
#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

enum { PAWN = 1, KNIGHT, BISHOP, ROOK, QUEEN, KING };
/* The most legal moves a position has under any law: its pieces' moves and, where pieces are dropped, every piece in
 * hand onto every empty square (5 kinds onto at most 62 squares). Every move list is this long. */
#define LP_CHESS_MOVES 1024
/* A law: the rules a game is played under, as firmware/chess.firmware declares it (Sequence 28, Games). A law governs
 * which moves are legal and what a move does; it is in no position's ID. Standard is all zero but castles. */
typedef struct LpChessLaw {
    char name[64];                 /* as a Variant tag writes it */
    uint8_t castles;               /* castling at all */
    uint8_t c960;                  /* castling as Chess960's rule (which holds Standard's) */
    uint8_t drops;                 /* a piece taken goes to its taker's hand (a promoted piece as a pawn) and is dropped as a move */
    uint8_t explodes;              /* a capture removes the taker and every piece but a pawn next to where it took */
    uint8_t forced;                /* a side that can capture must */
    uint8_t unroyal;               /* the king is a piece as any other: it is never in check */
    uint8_t king_promotes;         /* a pawn may become a king */
    uint8_t first_double;          /* a pawn on its side's first rank steps one or two */
    uint8_t no_check;              /* a move that gives check is not legal */
    uint8_t checks;                /* the checks given that end the game; 0 none */
    uint8_t goal_answered;         /* a White king on the goal ends the game only once Black cannot answer with its own */
    uint64_t goal;                 /* bit s: a king of either side on square s ends the game */
    char start[100];               /* the position it starts from, a FEN; empty: Standard's */
} LpChessLaw;
/* A position: the board, the side to move, castling rights (bit f: the rook on file f), the en passant square, and what
 * a law adds: the pieces in each side's hand (by kind), the squares whose piece was promoted (drops: taken, it goes to
 * hand as a pawn) and the checks each side has given. law: the rules it is played under; NULL is Standard. */
typedef struct { int8_t sq[64]; uint8_t side, rights[2]; int8_t ep; uint8_t c960; uint8_t hand[2][7]; uint8_t checks[2]; uint64_t promoted; const LpChessLaw *law; } Bd;
/* A move: from and to, the piece promoted to, a castling (the king onto its own rook), an en passant capture, or a drop
 * (the kind of piece put from hand onto to; from is to). */
typedef struct { uint8_t from, to, promo, castle, ep, drop; } Mv;

static const char PIECES[] = ".PNBRQK";
static inline int colour_of(int8_t p){ return p > 0 ? 0 : 1; }
static inline int king_sq(const Bd *b, int c){ int8_t k = c ? -KING : KING; for (int s = 0; s < 64; s++) if (b->sq[s] == k) return s; return -1; }
static inline uint32_t piece_cp(int8_t p){ char c = PIECES[abs(p)]; return (uint32_t)(p < 0 ? tolower((unsigned char)c) : c); }

void lp_chess_make(Bd *b, const Mv *m);
int lp_chess_gen(const Bd *b, Mv *out);
/* Every move before whether it leaves the mover's own king attacked (castling's transit squares still checked). */
int lp_chess_pseudo(const Bd *b, Mv *out);
void lp_chess_san_of(const Bd *b, const Mv *m, const Mv *all, int nall, int check, char *out);
/* The legal move of all (gen's) a SAN token names, its check or mate mark and suffix annotations (! ?) taken off as
 * written, or -1. The import format's over-specified squares and promotions without = are read too. */
int lp_chess_san_match(const Bd *b, const char *tok, size_t n, const Mv *all, int nall);
void lp_chess_board_start(Bd *b);
int lp_chess_board_fen(Bd *b, const char *fen, size_t n, int c960);
/* The position a law starts from (its start FEN, else Standard's), and a FEN read under a law: its board (a piece
 * marked ~ promoted; the pieces in hand after the board, [inside brackets] or as a ninth rank), side, castling, en
 * passant square, and the checks given (+W+B) or still to give (W+B). 0: it is no FEN. law NULL: Standard. */
int lp_chess_board_law_start(Bd *b, const LpChessLaw *law);
int lp_chess_board_law_fen(Bd *b, const char *fen, size_t n, const LpChessLaw *law);
/* The laws firmware/chess.firmware declares (path), read once; the law a Variant tag names (as written), or the
 * default law when v is NULL; NULL when no law has that name. Thread-safe. A reader that loads none reads
 * LAPLACE_CHESS_FIRMWARE, else chess.firmware beside LAPLACE_FIRMWARE, else knows Standard and Chess960 alone. */
int lp_chess_laws_load(const char *path);
const LpChessLaw *lp_chess_law_named(const char *v, size_t n);
/* The i-th name a law goes by (a law's own name, then those it is also called), or NULL past the last. */
const char *lp_chess_law_name(int i);
/* Override the chess firmware path used by lp_chess_law_named / lp_chess_search_policy and force reload on next access. */
void lp_chess_set_firmware_path(const char *path);
/* 1 when law is Standard chess (NULL or castling standard with all variant axes off); 0 for Chess960 and variants. */
int lp_chess_is_standard_law(const LpChessLaw *law);
/* Canonical UAX #29 entity ID of a non-Standard law's primary name (matching chess.c's r_text); 0 if law is Standard. */
int lp_chess_variant_tags(const lp_id **tags);
int lp_chess_variant_tag_id(const LpChessLaw *law, lp_id *out);
/* 1 when id is the canonical variant tag entity ID of any non-Standard chess law; 0 otherwise. */
int lp_chess_is_variant_tag_id(const lp_id *id);
/* What a position holds beyond [[piece, square]..., side, castling, en passant], each present only when there is any: the pieces in
 * hand as FEN writes them (White's Q R B N P, then Black's), the promoted squares in square order, and the checks
 * given as +W+B. A position's ID is [[piece, square]..., side, castling, en passant, these...]. */
typedef struct { uint32_t hand[64]; int nhand; uint8_t promoted[64]; int npromoted; uint32_t checks[16]; int nchecks; } LpChessExtra;
void lp_chess_extra(const Bd *b, LpChessExtra *out);
unsigned lp_chess_castle_mask(const Bd *b, int c);
int lp_chess_ep_square(const Bd *b);
void lp_chess_id_position(const Bd *b, lp_id *out);
void lp_chess_id_move(const Bd *b, const Mv *m, lp_id *out);
/* Exact deterministic 4D coordinate and compositional tier of a position, computed in C directly from tier0.bin via
 * exact __int128 centroids matching chess.c byte-for-byte with zero database round trips. Returns 1 on success, 0 if
 * tier0.bin could not be mapped. */
int lp_chess_coord_position(const Bd *b, lp_coord *out_coord, int16_t *out_tier);
/* A position's parts: a square [file, rank]; a castling mask's number, its decimal digits; a piece on a square
 * [piece, square]; the castling [White's mask, Black's mask]; the en passant field, a square or - (ep < 0).
 * id_position is the flat composition [[piece, square]... in square order, side, castling, en passant]. */
void lp_chess_id_square(int s, lp_id *out);
void lp_chess_id_number(unsigned v, lp_id *out);
void lp_chess_id_piece_square(int8_t p, int s, lp_id *out);
void lp_chess_id_castling(unsigned white, unsigned black, lp_id *out);
void lp_chess_id_en_passant(int ep, lp_id *out);
void lp_chess_id_board(const Bd *b, lp_id *out);
/* How a position stands by its law alone, its clocks and history aside (the fifty-move rule, repetition and material
 * are the caller's): play goes on, or White or Black has won (mate; Antichess's side with no move; the side left with
 * nothing; the hill or the goal reached; the checks given; the other king exploded), or it is drawn (stalemate; both
 * kings on the goal). */
enum { LP_CHESS_ON = 0, LP_CHESS_WHITE, LP_CHESS_BLACK, LP_CHESS_DRAW };
int lp_chess_result(const Bd *b);
typedef struct LpChessSearchPolicy {
    int32_t  max_depth;
    int32_t  quiesce_depth;
    uint64_t max_nodes;
    uint64_t max_wall_us;
    int32_t  syzygy_pieces;
    int32_t  book_weight;
    double   eval_scale;
    int32_t  knn_k;
    int32_t  frechet_weight;
    /* Variant terminal-axis & form-mask policy weights loaded from chess.firmware (zero hardcoded C magic numbers). */
    int32_t  law_check_cp;
    int32_t  law_goal_cp;
    int32_t  law_race_cp;
    int32_t  form_w[24];
    double temperature; /* centipawns, zero selects the maximum */
    int64_t seed;
    int32_t (*cancelled)(void *);
    void *cancel_context;
    void (*completed)(void *,int32_t,int32_t,uint64_t,uint64_t,uint64_t,const char *,uint32_t);
    void *progress_context;
    bool prepare_only; /* prefetch the same root evidence without searching */
    struct LpTrajField **prepared;
    const struct LpTrajField *prior; /* immutable, pinned to the same snapshot generation */
    uint64_t prior_nodes;
    double started;
} LpChessSearchPolicy;
LpChessSearchPolicy lp_chess_search_policy(void);
int lp_chess_trajectory_limits(int32_t *cap,int32_t *fan);
/* Whether colour c's king is attacked where it stands. */
int lp_chess_in_check(const Bd *b, int c);
/* A position's FEN, its first four fields (board, side, castling, the en passant square only where a legal capture
 * takes on it, as a position's ID has it), with a promoted piece marked ~ and the hands [inside brackets] where pieces
 * are dropped: what board_law_fen reads back to the same position. out: at least LP_CHESS_FEN bytes. */
#define LP_CHESS_FEN 160
size_t lp_chess_fen_of(const Bd *b, char *out);

/* ---- for readers: a position named by a FEN, and the positions a game plays */
/* The ID of the position a FEN's first four fields give (Standard castling: KQkq the a and h rooks of a king on e).
 * 1, or 0 when it is no FEN. */
int lp_chess_fen_position(const char *fen, size_t n, lp_id *out);
/* Every legal move of the position a FEN gives, in gen's order: its SAN (check and mate marked) and the ID of the
 * position it makes. The moves written (at most cap), or -1 when it is no FEN; 0 is a position with no legal move. */
typedef struct { char san[16]; lp_id position; uint8_t zeroing; } LpChessSuccessor;      /* zeroing: a capture or a pawn move (the 50-move rule starts again) */
int lp_chess_successors(const char *fen, size_t n, lp_id *position, LpChessSuccessor *out, int cap);
/* The legal move from before whose resulting canonical position has ID next_pos, returning its index in all_out
 * (0..*nall_out - 1), or -1 when no legal move from before produces next_pos. */
int lp_chess_find_transition(const Bd *before, const lp_id *next_pos, Mv *all_out, int *nall_out);
/* A game as PGN (tag pairs, movetext, a result) or movetext alone (an opening book's line), parsed by the tree-sitter
 * language given (the engine's grammars pgn or pgn_moves: LAPLACE_GRAMMARS), its main line replayed under the law its
 * Variant tag names (lp_chess_law_named; no tag: the default law, Standard when no laws are loaded) from its FEN tag's
 * position or the law's start: positions[i] the position after ply i (positions[0] the
 * one it starts in), and line the ID of [P0, P1, ..., Pn] (a line of no moves is its position P0). Variations,
 * comments and NAGs are annotations, not the line. Returns n + 1, the positions written (at most cap; a longer game
 * stops there), or 0 when the text does not parse or a move is not legal where it is played. */
size_t lp_chess_pgn_positions(const void *ts_language, const char *text, size_t n, lp_id *positions, size_t cap, lp_id *line);
/* The same replay, also capturing each ply's decoded board state in boards[0..n]. */
size_t lp_chess_pgn_boards(const void *ts_language, const char *text, size_t n, lp_id *positions, Bd *boards, size_t cap, lp_id *line);
/* The same replay, with the position the line ends in as a board (its law with it), for lp_chess_result. */
size_t lp_chess_pgn_end(const void *ts_language, const char *text, size_t n, lp_id *positions, size_t cap, Bd *end);

/* Pure deterministic structural/tactical form mask for a chess board position (Word 1 of lp_mask256:
 * chess_phase 3@64, chess_state 13@67, chess_white 24@80, chess_black 24@104).
 * Zero classical evaluation heuristics; strictly governed by manifest/banks.tsv. */
lp_mask256 lp_chess_board_form_mask(const Bd *b);
/* Format the active Word-1 chess form bank flags of m into a space-separated string in out (for diagnostics/tests). */
size_t lp_chess_form_mask_describe(const lp_mask256 *m, char *out, size_t cap);

#define make lp_chess_make
#define gen lp_chess_gen
#define san_of lp_chess_san_of
#define san_match lp_chess_san_match
#define board_start lp_chess_board_start
#define board_fen lp_chess_board_fen
#define board_law_fen lp_chess_board_law_fen
#define board_law_start lp_chess_board_law_start
#define castle_mask lp_chess_castle_mask
#define ep_square lp_chess_ep_square
#define id_position lp_chess_id_position
#define id_move lp_chess_id_move
#define in_check lp_chess_in_check

#endif
