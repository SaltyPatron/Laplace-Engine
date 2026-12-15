#ifndef LAPLACE_CHESS_OODA_H
#define LAPLACE_CHESS_OODA_H

#include "forward/query.h"

/* Gödel chess firmware auto-router & OODA legality/consequence verifier.
 * Returns:
 *   1 if this forward-pass request was handled as a chess turn (either answered with a verified
 *     substrate move or honestly rejected for an illegal move);
 *   0 if this request is not a chess turn (continue with general forward pass). */
int lp_chess_ooda_try_turn(const LpForwardRequest *req, const Firmware *fw, LpForwardResult *out);

#endif
