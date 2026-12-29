#ifndef LAPLACE_CHESS_OODA_H
#define LAPLACE_CHESS_OODA_H

#include "forward/program_evidence.h"
#include "chess_rules.h"

/* Gödel chess firmware auto-router & OODA legality/consequence verifier.
 * Returns:
 *   1 if this forward-pass request was handled as a chess turn (either answered with a verified
 *     substrate move or honestly rejected for an illegal move);
 *   0 if this request is not a chess turn (continue with general forward pass). */
int lp_chess_ooda_try_turn(State *st,const LpForwardRequest *req,const FrameInput *history,
                           LpForwardResult *out,FrameProjection *projection);
int lp_chess_history_board(lp_text *text,const FrameInput *history,Bd *board);

#endif
