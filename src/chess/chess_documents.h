#ifndef LAPLACE_API_CHESS_INTERNAL_H
#define LAPLACE_API_CHESS_INTERNAL_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "reader.h"
#include "walk.h"
#include "reader_input.h"
#include "engine_abi.h"
#include "laplace/highway.h"
#include "laplace/os.h"
#include "db/read_cache.h"
#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const lp_tier0_record *T0;
extern __thread lp_text *lane_context;

typedef struct OpeningBookCache OpeningBookCache;
OpeningBookCache **lp_engine_chess_book_slot(void);
OpeningBookCache *lp_engine_chess_book_get(const lp_id *generation);
void lp_engine_chess_book_put(OpeningBookCache *book);
void lp_chess_book_retain(OpeningBookCache *);
void lp_chess_book_free(OpeningBookCache *);
typedef struct {
    PGconn *pg;
    const lp_json *input;
    const char *source;
    char *output;
    size_t bytes;
    int status;
    LpEngineCancelled cancel;
    void *cancel_context;
} ChessDocument;
void chess_answer(ChessDocument *,int,const char *);
void chess_result(ChessDocument *,int,lp_buf *);
void chess_error(ChessDocument *,int,const char *,const char *);
const char *chess_optional_text(ChessDocument *,const lp_json *,const char *);
static inline int chess_valid_id(const char *s){
    lp_id id;
    return s && strlen(s)==32 && lp_id_unhex(s,&id);
}
void chess_read_position(ChessDocument *,const lp_json *);
void chess_read_game_openings(ChessDocument *,const lp_json *);
void chess_read_tablebase(ChessDocument *,const lp_json *);
void chess_read_play(ChessDocument *,const lp_json *);
void chess_read_players(ChessDocument *,const lp_json *);
void chess_read_player(ChessDocument *,const lp_json *);
void chess_read_games(ChessDocument *,const lp_json *);
void chess_read_game(ChessDocument *,const lp_json *);
void chess_read_game_audit(ChessDocument *,const lp_json *);
void chess_read_player_audit(ChessDocument *,const lp_json *);
#include "chess_rules.h"
#include "chess_search.h"

#define RECORD_BATCH 16384

typedef struct {
    lp_id fide_node, name, elo;
    uint8_t has_fide, has_name, has_elo;
} SeatInfo;

typedef struct {
    lp_id rec, line, meta, clocks, notes;
    uint8_t has_line, has_meta, has_clocks, has_notes, replays;
    SeatInfo seat[2];
    uint32_t res_cp;              /* '1', '0', '=', '*', or 0 when no meta */
    lp_id date, event, site, round, eco, tc, variant, counters;
    uint8_t has_date, has_event, has_site, has_round, has_eco, has_tc, tc_is_tuple, has_variant, has_counters;
    int64_t order;
    int side;                     /* 0 White, 1 Black, -1 none */
} Game;

typedef struct { Game *g; size_t n, cap; Reader *rd; } Load;
typedef struct { lp_id *id; uint32_t *said; size_t n; } Verts;
typedef struct { lp_idmap *at; Verts *v; size_t n; } Paths;
typedef lp_vec(lp_id) ChessIdVec;

static inline void unavailable(ChessDocument *c){ chess_answer(c, 503, "{\"error\":\"database\"}"); }

typedef struct { char san[16], uci[8], fen[LP_CHESS_FEN + 24]; lp_id position; int white_moved; } Ply;
typedef struct { Ply *p; size_t n; char start[LP_CHESS_FEN + 24]; int complete, custom_start; } Replay;

typedef enum { ALIAS_FIDE = 0, ALIAS_CHESSCOM = 1, ALIAS_LICHESS = 2 } AliasKind;
typedef struct {
    lp_id name_id;
    char *name;
    AliasKind kind;
    long games;
    double rating;
    int64_t matches;
    uint8_t stood;
} FideAlias;
typedef struct {
    int valid;
    lp_id fnode;
    char id[32];
    char *name;
    const char *title;
    char *federation;
    const char *sex;
    const char *flag;
    int has_birth_year, birth_year;
    int has_standard, standard;
    int has_rapid, rapid;
    int has_blitz, blitz;
    lp_vec(FideAlias) aliases;
} FideProfile;

typedef struct { lp_id id; int alias_idx; } ChessAliasExtra;
typedef lp_vec(ChessAliasExtra) ChessAliasExtras;
PGresult *lp_chess_read_player(PGconn *pg, Reader *rd, const char *name, lp_id value,
                               int limit, int offset, int opponents, FideProfile *out,
                               ChessAliasExtras *extras, char *err, size_t err_size);
typedef struct {
    uint8_t has_fide;
    lp_id fnode;
    lp_id digits_id;
    char digits[32];
    const char *title;
} FideLink;

/* Shared helpers in chess_documents_games.c */
Hold *lp_chess_holds_claims_req(PGconn *pg, const lp_id *keys, int nkeys, const lp_id *required, int64_t cap,
                                int16_t endpoint, int standing, int *hub, int *nout);
int lp_chess_is_cp(const lp_id *id);
int lp_chess_cp_is(const lp_id *id, uint32_t c);
Verts lp_chess_verts_of(const uint8_t *ewkb, size_t len);
void lp_chess_verts_free(Verts *v);
void lp_chess_paths_init(Paths *p);
void lp_chess_paths_add_ids(PGconn *pg, const lp_id *ids, size_t n, Paths *p);
void lp_chess_paths_read(PGconn *pg, const lp_id *ids, size_t n, Paths *p);
const Verts *lp_chess_path_at(const Paths *p, const lp_id *id);
void lp_chess_paths_free(Paths *p);
int lp_chess_parse_uint_str(const char *s, unsigned *out);
int lp_chess_uint_from_reader(Reader *rd, const lp_id *id, unsigned *out);
const char *lp_chess_result_str(const Game *g);
char *lp_chess_date_text(Reader *rd, const Game *g);
char *lp_chess_tc_text(Reader *rd, const Game *g);
void lp_chess_emit_str(lp_buf *o, const char *s);
void lp_chess_emit_opt_id(lp_buf *o, Reader *rd, const char *key, const lp_id *id, int has);
const char *lp_chess_termination_label(int slot);
const char *lp_chess_speed_label(int slot);
int lp_chess_read_record_mask_slots(PGconn *pg, const lp_id *rec, int *term_out, int *speed_out, int *strength_out, uint32_t *game_flags_out);
Game *lp_chess_game_add(Load *L, const lp_id *rec);
void lp_chess_games_load_mode(PGconn *pg, Load *L, int mode);
void lp_chess_load_free(Load *L);

/* Replay helpers in chess_documents_replay.c */
void lp_chess_game_replay(PGconn *pg, const Load *L, const Paths *lines, const Game *g, Replay *r);
void lp_chess_game_replay_boards(PGconn *pg, const Load *L, const Paths *lines, const Game *g, Replay *r, Bd **boards_out);
void lp_chess_emit_movetext(lp_buf *o, const Replay *r, const char *result);
void lp_chess_lines_read(PGconn *pg, const Load *L, const size_t *page, size_t n, Paths *p);
void lp_chess_clocks_read(PGconn *pg, Reader *rd, const Game *g, char **out, size_t nply);
void lp_chess_clocks_read_ds(PGconn *pg, Reader *rd, const Game *g, int *out_ds, size_t nply);
void lp_chess_emit_row(lp_buf *o, PGconn *pg, const Load *L, const Paths *lines, const Game *g, int player);

/* Opening book cache in chess_documents.c */
typedef struct {
    lp_id position, line;
    char eco[16];
    char name[160];
    int plies, has_line, stood, is_system;
    double rating, deviation;
} LpOpeningEntry;
int lp_chess_opening_book_ensure(PGconn *pg);
int lp_chess_opening_max_system_ply(void);
const LpOpeningEntry *lp_chess_opening_at(const lp_id *position);
const LpOpeningEntry *lp_chess_opening_deepest(const lp_id *positions, size_t n, int *ply_out);
const LpOpeningEntry *lp_chess_opening_deepest_boards(const lp_id *positions, const Bd *boards, size_t n, int *ply_out);
lp_idmap *lp_chess_opening_systems_batch(PGconn *pg, const lp_id *pos_ids, size_t npos);
const LpOpeningEntry *lp_chess_opening_deepest_with_hits(const lp_id *positions, size_t n, lp_idmap *sys_hits, int *ply_out);

/* FIDE helpers in chess_documents_fide.c */
extern __thread lp_id lp_chess_T_FIDE;
int lp_chess_fide_ready(void);
int lp_chess_alias_cmp(const void *a, const void *b);
void lp_chess_fide_profile_free(FideProfile *p);
void lp_chess_collect_case_variant_handles(PGconn *pg, const char *probe, ChessIdVec *out);
void lp_chess_resolve_fide_links(PGconn *pg, Reader *rd, const lp_id *names, size_t nnames, int load_titles, FideLink *out);
int lp_chess_load_fide_profile(PGconn *pg, Reader *rd, const lp_id *fnode, const char *fide_digits, FideProfile *out);
void lp_chess_emit_fide_profile_json(lp_buf *o, const FideProfile *fide);

#endif
