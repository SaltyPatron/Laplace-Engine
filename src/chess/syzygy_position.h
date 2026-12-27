#ifndef LAPLACE_SYZYGY_POSITION_H
#define LAPLACE_SYZYGY_POSITION_H

#include "chess_rules.h"

typedef struct {
    lp_idmap *pair, *square;
    lp_id white, black, none, castle_none;
} SyzygyDecoder;

void syzygy_decoder_init(SyzygyDecoder *d);
void syzygy_decoder_free(SyzygyDecoder *d);
/* A null board requests endpoint recognition, including starting positions
 * with castling rights. A decoded tablebase candidate must round-trip. */
int syzygy_position(const SyzygyDecoder *d, const lp_id *id, const lp_id *parts,
                    size_t n, int pieces, Bd *board);
#endif
