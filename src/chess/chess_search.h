#ifndef LAPLACE_CHESS_SEARCH_H
#define LAPLACE_CHESS_SEARCH_H

#include "chess_rules.h"
#include "reader.h"

enum { LP_CHESS_SEARCH_LINE=32, LP_CHESS_SEARCH_DEPTH=64 };
typedef struct LpChessSearchResult {
    char     best_uci[8];
    char     best_san[16];
    lp_id    position_id;
    lp_id    move_id;
    lp_id    next_position_id;
    lp_id    claim_id;
    int32_t  score_cp;
    int32_t  depth_reached;
    uint64_t nodes_searched;
    uint64_t wall_us;
    uint64_t db_probes;
    int32_t  syzygy_wdl;
    int      from_syzygy;
    int      from_book;
    int32_t  knn_hits;
    int32_t  traj_curves;
    char     source[24];
    uint32_t npv;
    char pv[LP_CHESS_SEARCH_LINE][8];
} LpChessSearchResult;

PGresult *lp_chess_continuation_rows(PGconn *,const lp_id *,const lp_id *,int,
                                     const lp_id *,int32_t,int32_t,char *,size_t);
void lp_chess_transition_id(const lp_id *,const lp_id *,const lp_id *,lp_id *);
int lp_chess_apply_uci(Bd *,const char *);
int lp_chess_move_uci(const Mv *m, const Bd *b, char out[8]);
uint64_t lp_chess_board_hash(const Bd *b);
/* Status 3 means the trajectory probe failed. No search decision is valid. */
int lp_chess_search(PGconn *pg, const char *fen, const char *variant,
                    const lp_id *witnesses, int nwitnesses, int scoped,
                    const LpChessSearchPolicy *policy_override, LpChessSearchResult *out);
int lp_chess_search_with_history(PGconn *pg, const char *fen, const char *variant,
                                 const lp_id *witnesses, int nwitnesses, int scoped,
                                 const uint64_t *history_hashes, int n_history,
                                 const LpChessSearchPolicy *policy_override, LpChessSearchResult *out);

#endif
