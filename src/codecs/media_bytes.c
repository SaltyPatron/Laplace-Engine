#include "codecs.h"
#include <stdlib.h>
#include <string.h>

/* Reversible packaging through the shared decimal scalar alphabet. */
Ref lp_codec_blocks(Ref *items, size_t n){
    if (!n) return (Ref){ 0 };
    if (n == 1) return items[0];
    if (n <= 4096) return compose(items, (uint32_t)n, ref_above(items, n));
    size_t nup = (n + 4095) / 4096;
    Ref *up = malloc(sizeof *up * nup);
    for (size_t i = 0; i < nup; i++) {
        size_t a = i * 4096;
        size_t k = n - a < 4096 ? n - a : 4096;
        up[i] = k == 1 ? items[a] : compose(items + a, (uint32_t)k, ref_above(items + a, k));
    }
    Ref res = lp_codec_blocks(up, nup);
    free(up);
    return res;
}

Ref lp_codec_bytes(const lp_scalars *sc, const uint8_t *bytes, size_t n){
    if (!n) return (Ref){ 0 };
    if (n == 1u) return lp_scalar_u8(sc, bytes[0]);
    size_t nblk = (n + 4095u) / 4096u;
    Ref *blks = malloc(sizeof *blks * nblk);
    Ref *brefs = malloc(sizeof *brefs * (n < 4096u ? n : 4096u));
    for (size_t b = 0; b < nblk; b++) {
        size_t off = b * 4096u;
        size_t cnt = n - off < 4096u ? n - off : 4096u;
        for (size_t k = 0; k < cnt; k++) brefs[k] = lp_scalar_u8(sc, bytes[off + k]);
        blks[b] = cnt == 1u ? brefs[0] : compose(brefs, (uint32_t)cnt, ref_above(brefs, cnt));
    }
    free(brefs);
    Ref root = lp_codec_blocks(blks, nblk);
    free(blks);
    return root;
}

static int collect_u8_leaf_block(LpCodecReader *cr, const lp_id *id,
                                 size_t expected_cap, size_t total_len,
                                 size_t *cursor, uint8_t *dst){
    size_t rem = total_len - *cursor;
    size_t expected = rem < expected_cap ? rem : expected_cap;
    if (expected == 1u) {
        uint8_t b = 0;
        if (!lp_codec_decode_u8_cr(cr, id, &b)) return 0;
        dst[(*cursor)++] = b;
        return 1;
    }
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, id, &ch, &nch)) return 0;
    size_t got = 0;
    for (size_t i = 0; i < nch; i++) {
        uint8_t b = 0;
        if (!lp_codec_decode_u8_cr(cr, &ch[i].id, &b) || *cursor + ch[i].run > total_len) {
            free(ch);
            return 0;
        }
        memset(dst + *cursor, b, ch[i].run);
        *cursor += ch[i].run;
        got += ch[i].run;
    }
    free(ch);
    return got == expected;
}

static int collect_u8_tree(LpCodecReader *cr, const lp_id *id, int depth,
                           size_t total_len, size_t *cursor, uint8_t *dst){
    if (*cursor >= total_len) return 0;
    /* Singleton parents collapse in the last, partially populated branch. */
    if (depth == 0 || total_len - *cursor <= 4096u) return collect_u8_leaf_block(cr, id, 4096u, total_len, cursor, dst);
    lp_realize_child *ch = NULL; size_t nch = 0;
    if (!lp_codec_node_runs(cr, id, &ch, &nch)) return 0;
    for (size_t i = 0; i < nch; i++) {
        for (uint32_t r = 0; r < ch[i].run; r++) {
            if (!collect_u8_tree(cr, &ch[i].id, depth - 1, total_len, cursor, dst)) {
                free(ch);
                return 0;
            }
        }
    }
    free(ch);
    return 1;
}

int lp_codec_unpack_bytes(LpCodecReader *cr, const lp_id *id, size_t total_len, uint8_t *dst){
    if (!total_len) return 1;
    if (total_len == 1u) return lp_codec_decode_u8_cr(cr, id, dst);
    uint64_t nb = (total_len + 4095u) / 4096u;
    int depth = 0;
    while (nb > 1u) { depth++; nb = (nb + 4095u) / 4096u; }
    size_t cur = 0;
    return collect_u8_tree(cr, id, depth, total_len, &cur, dst) && cur == total_len;
}
