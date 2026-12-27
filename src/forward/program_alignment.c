/* Sequence alignment over the authorized, prefetched description DAG. */
#include "program_internal.h"

/* Count strictly ordered pairs in the same reduction as the merge.
 * Equal positions give no evidence for precedence. */
static uint64_t ordered_pairs(size_t *v, size_t *tmp, size_t n){
    if (n < 2) return 0;
    size_t m = n / 2;
    uint64_t pairs = ordered_pairs(v, tmp, m);
    pairs += ordered_pairs(v + m, tmp + m, n - m);
    size_t a = 0, b = m;
    for (size_t k = 0; k < n; k++) {
        if (a < m && (b == n || v[a] < v[b])) {
            pairs += n - b;
            tmp[k] = v[a++];
        } else tmp[k] = v[b++];
    }
    memcpy(v, tmp, n * sizeof *v);
    return pairs;
}

static void bind_position(const State *st, const Bits *hits, const Bits *anchors,
                          size_t *position, size_t ordinal, uint32_t *left){
    if (!hits) return;
    for (int w = 0; w < position_words(st) && *left; w++) {
        uint64_t live = bit_word(hits, w) & bit_word(anchors, w);
        for (; live && *left; live &= live - 1) {
            int i = 64 * w + __builtin_ctzll(live);
            if (i >= st->nocc || position[i] != SIZE_MAX) continue;
            position[i] = ordinal++;
            --*left;
        }
    }
}

double lp_program_alignment(State *st, const lp_id *root, const Bits *anchors, Bits *found){
    if (!st->nocc) return 1.0;
    size_t *pos = lp_alloc((size_t)st->nocc * sizeof *pos);
    for (int i = 0; i < st->nocc; i++) pos[i] = SIZE_MAX;
    lp_vec(lp_realize_child) stack = {0};
    lp_push(&stack, ((lp_realize_child){*root,1,0}));
    lp_idmap *active = lp_idmap_sized(sizeof(bool));
    size_t ordinal = 0;
    while (stack.n) {
        lp_realize_child node = stack.v[--stack.n];
        if (!node.run) {
            bool *ancestor = lp_idmap_lookup(active, &node.id);
            *ancestor = false;
            continue;
        }
        size_t n = 0;
        const lp_realize_child *ch;
        if (!reader_cached_children(st->rd, &node.id, &ch, &n)) {
            if (!envelope_hit(st)) st->path_error = 1;
            break;
        }
        if (!ch) continue;
        /* Descend through sentence and paragraph handles. Runs of
         * compositions recur in path order, never transposed by child. */
        int compound = 0;
        for (size_t j = 0; j < n; j++)
            if (reader_part_visible(ch+j) && lp_tier0_codepoint(T0, &ch[j].id) < 0) {
                compound = 1;
                break;
            }
        uint32_t count = compound ? 1 : node.run, left = count;
        bind_position(st, lp_idmap_lookup(st->occurrence_keys, &node.id), anchors, pos, ordinal, &left);
        if (left && st->forms)
            bind_position(st, lp_idmap_lookup(st->forms, &node.id), anchors, pos, ordinal + (count - left), &left);
        if (!compound) {
            if (count >= SIZE_MAX - ordinal) { st->path_error = 1; break; }
            ordinal += count;
            continue;
        }
        bool fresh;
        bool *ancestor = lp_idmap_get(active, &node.id, &fresh);
        if (!fresh && *ancestor) { st->path_error = 1; break; }
        *ancestor = true;
        if (node.run > 1) { node.run--; lp_push(&stack, node); }
        /* Close this ancestor before the next sibling or run. */
        lp_push(&stack, ((lp_realize_child){node.id,0,0}));
        for (size_t j = n; j-- > 0;)
            if (reader_part_visible(ch+j) && lp_tier0_codepoint(T0, &ch[j].id) < 0)
                lp_push(&stack, ch[j]);
    }
    lp_idmap_free(active);
    lp_vec_free(&stack);

    /* Compact in occurrence order only after measuring the original gaps. */
    size_t nm = 0, words = 0;
    double excess = 0.0;
    for (int i = 0; i < st->nocc; i++) {
        if (st->composed[i]) words++;
        if (pos[i] == SIZE_MAX) continue;
        bit_set(st->pool, found, i);
        if (nm) {
            size_t a = pos[nm-1], b = pos[i];
            size_t gap = a < b ? b-a : a-b;
            size_t span = words ? words : 1;
            if (gap > span) excess += (double)(gap - span);
        }
        pos[nm++] = pos[i];
        words = 0;
    }
    double alignment = 1.0;
    if (nm > 1) {
        size_t *tmp = lp_alloc(nm * sizeof *tmp);
        uint64_t total = (uint64_t)nm * (nm - 1) / 2;
        uint64_t ordered = ordered_pairs(pos, tmp, nm);
        lp_free(tmp);
        double gap_factor = 1.0 / (1.0 + excess / (double)(nm-1) * st->fw->lambda);
        double order_factor = 1.0 - (double)(total - ordered) / (double)total * st->fw->lambda;
        alignment = lp_cond_series(gap_factor, order_factor);
    }
    lp_free(pos);
    return alignment;
}
