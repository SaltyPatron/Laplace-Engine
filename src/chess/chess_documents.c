/* Chess reads: the openings a position is named by, the openings a game passes through, and a position's tablebase read.
 *
 * A position's ID is the Engine's (chess_rules.c in laplace_engine_reader: a FEN, or a game's PGN parsed by the
 * engine's own pgn grammar and replayed); nothing here knows a chess rule. An opening book row names the position its
 * line ends in ([P, "opening name", name] and [P, "Encyclopaedia of Chess Openings code", eco], recipes/openings), and
 * its record holds the line [P0, M0, ..., Pn], its route. The read is one containment walk, batched per request:
 *   1. the recorded lines that hold the positions asked about (laplace_holders, each key, occurrences);
 *   2. the positions at or before each one along those lines, with the positions asked about themselves;
 *   3. the claims that hold those positions (laplace_holders, claims, with their standings), kept where the position
 *      is the claim's subject and its predicate the opening name or the ECO code;
 *   4. each named position's own opening line, the shortest recorded line that ends in it (laplace_holders again);
 *   5. the names and codes as text (the reader's batched prefetch).
 * An opening named at or before a position along any recorded line through it is an opening of that position. Its
 * line is its own line and plies that line's moves. Only a checked recorded trajectory can establish book membership. */
#include "chess_documents.h"
#include "chess_rules.h"
#include "chess_search.h"
#include "chess_tablebase.h"

/* Partial-board opening system (e.g. The Cow, Hippopotamus, Hedgehog): attested in the substrate on a canonical
 * [piece, square] setup entity and matched against full board positions by piece-square containment. */
typedef struct {
    LpOpeningEntry entry;
    lp_id *ps_ids;
    int8_t *pieces;
    uint8_t *squares;
    size_t nps;
    int max_ply;
} LpOpeningSystem;

/* Shared immutable opening index pinned on the handle and leased per lane. */
struct OpeningBookCache {
    LpOpeningEntry *entries;
    size_t n, cap;
    lp_idmap *by_pos;       /* position lp_id -> int index into entries */
    LpOpeningSystem *systems;
    size_t nsystems, cap_systems;
    int max_system_ply;
    lp_id generation;
    bool stamped;
    int max_plies;
    int ready;
    volatile long refs;
};

static pthread_mutex_t book_ref_mu = PTHREAD_MUTEX_INITIALIZER;

void lp_chess_book_retain(OpeningBookCache *book){
    if(!book)return;
    pthread_mutex_lock(&book_ref_mu);
    book->refs++;
    pthread_mutex_unlock(&book_ref_mu);
}

void lp_chess_book_free(OpeningBookCache *book){
    if(!book)return;
    long left=0;
    pthread_mutex_lock(&book_ref_mu);
    left=--book->refs;
    pthread_mutex_unlock(&book_ref_mu);
    if(left>0)return;
    free(book->entries);
    if(book->by_pos)lp_idmap_free(book->by_pos);
    for (size_t i = 0; i < book->nsystems; i++) {
        free(book->systems[i].ps_ids);
        free(book->systems[i].pieces);
        free(book->systems[i].squares);
    }
    free(book->systems);
    free(book);
}

static int predicates(lp_id *name, lp_id *eco);
static int system_predicates(lp_id *sys_name, lp_id *sys_ply);
static int line_run_of(const uint8_t *ewkb, size_t len, lp_id **out_ids);

static int decode_ps_entity(const Paths *ps_paths, const Paths *sq_paths, const lp_id *ps_id, int8_t *piece_out, uint8_t *sq_out){
    const Verts *pv = lp_chess_path_at(ps_paths, ps_id);
    if (!pv || pv->n != 2) return 0;
    int64_t pc = lp_tier0_codepoint(T0, &pv->id[0]);
    if (pc <= 0 || pc >= 128 || pc == '.') return 0;
    const char *w = strchr(PIECES, toupper((int)pc));
    if (!w) return 0;
    const Verts *sv = lp_chess_path_at(sq_paths, &pv->id[1]);
    if (!sv || sv->n != 2) return 0;
    int64_t fc = lp_tier0_codepoint(T0, &sv->id[0]);
    int64_t rc = lp_tier0_codepoint(T0, &sv->id[1]);
    if (fc < 'a' || fc > 'h' || rc < '1' || rc > '8') return 0;
    *piece_out = (int8_t)((w - PIECES) * (isupper((int)pc) ? 1 : -1));
    *sq_out = (uint8_t)((rc - '1') * 8 + (fc - 'a'));
    return 1;
}

int lp_chess_opening_book_ensure(PGconn *pg){
    if (!pg || !lane_context) return 0;
    lp_id name_pred, eco_pred, sys_name_pred, sys_ply_pred;
    if (!predicates(&name_pred, &eco_pred) || !system_predicates(&sys_name_pred, &sys_ply_pred)) return 0;
    const DbReadScope *scope=db_cache_active(pg);
    OpeningBookCache **slot=lp_engine_chess_book_slot();
    OpeningBookCache *book=*slot;
    if(book && book->ready && scope && book->stamped && lp_id_eq(&scope->generation,&book->generation))
        return book->n > 0 || book->nsystems > 0;
    if(scope){
        OpeningBookCache *shared=lp_engine_chess_book_get(&scope->generation);
        if(shared){
            lp_chess_book_free(book);
            *slot=shared;
            return shared->n > 0 || shared->nsystems > 0;
        }
    }
    lp_chess_book_free(book);
    *slot=book=calloc(1,sizeof *book);
    if(!book)return 0;
    book->refs=1;
    if(scope){book->generation=scope->generation;book->stamped=true;}
    long cur_cnt = holds_count(pg, &name_pred, 1, 1);
    long sys_cnt = holds_count(pg, &sys_name_pred, 1, 1);
    book->by_pos = lp_idmap_sized(sizeof(int));
    if (cur_cnt <= 0 && sys_cnt <= 0) { book->ready = 1; return 0; }

    /* Order: 0=exact opening name, 1=system name, 2=system max ply, 3=ECO code (attaches to whichever map owns subject). */
    lp_id preds[4] = { name_pred, sys_name_pred, sys_ply_pred, eco_pred };
    int nh = 0;
    int hub[8] = { 0 };
    Hold *h = holds_capped(pg, preds, 4, -1, 1, 1, hub, &nh);
    lp_id *name_ids = NULL, *eco_ids = NULL;
    lp_id *sys_name_ids = NULL, *sys_eco_ids = NULL, *sys_ply_ids = NULL;
    lp_idmap *sys_by_setup = lp_idmap_sized(sizeof(int));
    lp_idmap *texts = lp_idmap_new();
    /* Two passes over h[] (hold_order sorts by claim entity hash, not src):
     * Pass 1 populates book->by_pos (src==0) and sys_by_setup (src==1);
     * Pass 2 attaches max_ply (src==2) and ECO codes (src==3) to whichever map owns the subject. */
    for (int pass = 0; pass < 2; pass++) {
        for (int k = 0; k < nh; k++) {
            if (!h[k].claim || h[k].src < 0 || h[k].src > 3) continue;
            if ((pass == 0 && h[k].src > 1) || (pass == 1 && h[k].src < 2)) continue;
            lp_id part[3];
            if (lp_path_ids(h[k].path, (size_t)h[k].path_len, part, 3) != 3) continue;
            if (h[k].src == 0 && lp_id_eq(&part[1], &name_pred)) {
                bool fresh = false;
                size_t bslot = lp_idmap_put(book->by_pos, &part[0], &fresh);
                int *idxp = (int *)lp_idmap_at(book->by_pos, bslot);
                if (fresh) {
                    if (book->n == book->cap) {
                        size_t nc = book->cap ? book->cap * 2 : 4096;
                        book->entries = realloc(book->entries, nc * sizeof(LpOpeningEntry));
                        name_ids = realloc(name_ids, nc * sizeof(lp_id));
                        eco_ids  = realloc(eco_ids,  nc * sizeof(lp_id));
                        book->cap = nc;
                    }
                    memset(&book->entries[book->n], 0, sizeof(LpOpeningEntry));
                    book->entries[book->n].position = part[0];
                    book->entries[book->n].plies = -1;
                    memset(&name_ids[book->n], 0, sizeof(lp_id));
                    memset(&eco_ids[book->n], 0, sizeof(lp_id));
                    *idxp = (int)book->n++;
                }
                int idx = *idxp;
                LpOpeningEntry *e = &book->entries[idx];
                if (!e->name[0] || (h[k].stood && (!e->stood || h[k].r.rating > e->rating))) {
                    name_ids[idx] = part[2];
                    e->name[0] = 1;
                    e->stood = h[k].stood;
                    if (h[k].stood) { e->rating = h[k].r.rating; e->deviation = h[k].r.deviation; }
                    lp_idmap_put(texts, &part[2], NULL);
                }
            } else if (h[k].src == 1 && lp_id_eq(&part[1], &sys_name_pred)) {
                bool fresh = false;
                size_t sslot = lp_idmap_put(sys_by_setup, &part[0], &fresh);
                int *idxp = (int *)lp_idmap_at(sys_by_setup, sslot);
                if (fresh) {
                    if (book->nsystems == book->cap_systems) {
                        size_t nc = book->cap_systems ? book->cap_systems * 2 : 32;
                        book->systems = realloc(book->systems, nc * sizeof(LpOpeningSystem));
                        sys_name_ids = realloc(sys_name_ids, nc * sizeof(lp_id));
                        sys_eco_ids  = realloc(sys_eco_ids,  nc * sizeof(lp_id));
                        sys_ply_ids  = realloc(sys_ply_ids,  nc * sizeof(lp_id));
                        book->cap_systems = nc;
                    }
                    memset(&book->systems[book->nsystems], 0, sizeof(LpOpeningSystem));
                    book->systems[book->nsystems].entry.position = part[0];
                    book->systems[book->nsystems].entry.plies = -1;
                    book->systems[book->nsystems].entry.is_system = 1;
                    book->systems[book->nsystems].max_ply = 24;
                    memset(&sys_name_ids[book->nsystems], 0, sizeof(lp_id));
                    memset(&sys_eco_ids[book->nsystems], 0, sizeof(lp_id));
                    memset(&sys_ply_ids[book->nsystems], 0, sizeof(lp_id));
                    *idxp = (int)book->nsystems++;
                }
                int idx = *idxp;
                LpOpeningEntry *e = &book->systems[idx].entry;
                if (!e->name[0] || (h[k].stood && (!e->stood || h[k].r.rating > e->rating))) {
                    sys_name_ids[idx] = part[2];
                    e->name[0] = 1;
                    e->stood = h[k].stood;
                    if (h[k].stood) { e->rating = h[k].r.rating; e->deviation = h[k].r.deviation; }
                    lp_idmap_put(texts, &part[2], NULL);
                }
            } else if (h[k].src == 2 && lp_id_eq(&part[1], &sys_ply_pred)) {
                int64_t sslot = lp_idmap_find(sys_by_setup, &part[0]);
                if (sslot >= 0) {
                    int idx = *(const int *)lp_idmap_at(sys_by_setup, (size_t)sslot);
                    sys_ply_ids[idx] = part[2];
                    book->systems[idx].max_ply = -1; /* mark populated for text hydration */
                    lp_idmap_put(texts, &part[2], NULL);
                }
            } else if (h[k].src == 3 && lp_id_eq(&part[1], &eco_pred)) {
                int64_t sslot = lp_idmap_find(sys_by_setup, &part[0]);
                if (sslot >= 0) {
                    int idx = *(const int *)lp_idmap_at(sys_by_setup, (size_t)sslot);
                    if (!book->systems[idx].entry.eco[0]) {
                        sys_eco_ids[idx] = part[2];
                        book->systems[idx].entry.eco[0] = 1;
                        lp_idmap_put(texts, &part[2], NULL);
                    }
                } else {
                    int64_t bslot = lp_idmap_find(book->by_pos, &part[0]);
                    if (bslot >= 0) {
                        int idx = *(const int *)lp_idmap_at(book->by_pos, (size_t)bslot);
                        if (!book->entries[idx].eco[0]) {
                            eco_ids[idx] = part[2];
                            book->entries[idx].eco[0] = 1;
                            lp_idmap_put(texts, &part[2], NULL);
                        }
                    }
                }
            }
        }
    }
    holds_free(h, nh);
    lp_idmap_free(sys_by_setup);

    if (book->n > 0 || book->nsystems > 0) {
        Reader *rd = reader_new(pg);
        if (lp_idmap_count(texts))
            reader_prefetch(rd, lp_idmap_keys(texts), lp_idmap_count(texts), 200);
        for (size_t i = 0; i < book->n; i++) {
            LpOpeningEntry *e = &book->entries[i];
            if (e->name[0]) {
                char *t = reader_text(rd, &name_ids[i], 158);
                snprintf(e->name, sizeof e->name, "%s", t ? t : "");
                free(t);
            }
            if (e->eco[0]) {
                char *t = reader_text(rd, &eco_ids[i], 15);
                snprintf(e->eco, sizeof e->eco, "%s", t ? t : "");
                free(t);
            }
        }
        for (size_t i = 0; i < book->nsystems; i++) {
            LpOpeningSystem *s = &book->systems[i];
            if (s->entry.name[0]) {
                char *t = reader_text(rd, &sys_name_ids[i], 158);
                snprintf(s->entry.name, sizeof s->entry.name, "%s", t ? t : "");
                free(t);
            }
            if (s->entry.eco[0]) {
                char *t = reader_text(rd, &sys_eco_ids[i], 15);
                snprintf(s->entry.eco, sizeof s->entry.eco, "%s", t ? t : "");
                free(t);
            }
            if (s->max_ply < 0) {
                unsigned mp = 24;
                s->max_ply = lp_chess_uint_from_reader(rd, &sys_ply_ids[i], &mp) && mp >= 2 && mp <= 200 ? (int)mp : 24;
            }
        }
        reader_free(rd);
    }
    lp_idmap_free(texts);
    free(name_ids); free(eco_ids);
    free(sys_name_ids); free(sys_eco_ids); free(sys_ply_ids);

    /* Hydrate partial-board system piece-square constraints from each setup entity's physicality.path. */
    if (book->nsystems > 0) {
        lp_id *setup_ids = malloc(sizeof(lp_id) * book->nsystems);
        for (size_t i = 0; i < book->nsystems; i++) setup_ids[i] = book->systems[i].entry.position;
        Paths setup_paths; lp_chess_paths_read(pg, setup_ids, book->nsystems, &setup_paths);
        free(setup_ids);

        lp_vec(lp_id) uniq_ps = { 0 };
        lp_idmap *seen_ps = lp_idmap_new();
        for (size_t i = 0; i < book->nsystems; i++) {
            const Verts *sv = lp_chess_path_at(&setup_paths, &book->systems[i].entry.position);
            if (!sv || sv->n < 2) continue;
            for (size_t k = 0; k < sv->n; k++) {
                bool fr; lp_idmap_put(seen_ps, &sv->id[k], &fr);
                if (fr) lp_push(&uniq_ps, sv->id[k]);
            }
        }
        lp_idmap_free(seen_ps);

        Paths ps_paths; lp_chess_paths_read(pg, uniq_ps.v, uniq_ps.n, &ps_paths);
        lp_vec(lp_id) uniq_sq = { 0 };
        lp_idmap *seen_sq = lp_idmap_new();
        for (size_t i = 0; i < uniq_ps.n; i++) {
            const Verts *pv = lp_chess_path_at(&ps_paths, &uniq_ps.v[i]);
            if (!pv || pv->n != 2) continue;
            bool fr; lp_idmap_put(seen_sq, &pv->id[1], &fr);
            if (fr) lp_push(&uniq_sq, pv->id[1]);
        }
        lp_idmap_free(seen_sq);
        lp_vec_free(&uniq_ps);

        Paths sq_paths; lp_chess_paths_read(pg, uniq_sq.v, uniq_sq.n, &sq_paths);
        lp_vec_free(&uniq_sq);

        size_t valid_n = 0;
        for (size_t i = 0; i < book->nsystems; i++) {
            LpOpeningSystem *s = &book->systems[i];
            const Verts *sv = lp_chess_path_at(&setup_paths, &s->entry.position);
            if (!sv || sv->n < 2 || !s->entry.name[0]) continue;
            lp_id *ps_ids = malloc(sizeof(lp_id) * sv->n);
            int8_t *pieces = malloc(sizeof(int8_t) * sv->n);
            uint8_t *squares = malloc(sizeof(uint8_t) * sv->n);
            int ok = 1;
            for (size_t k = 0; k < sv->n; k++) {
                ps_ids[k] = sv->id[k];
                if (!decode_ps_entity(&ps_paths, &sq_paths, &sv->id[k], &pieces[k], &squares[k])) { ok = 0; break; }
            }
            if (!ok) { free(ps_ids); free(pieces); free(squares); continue; }
            s->ps_ids = ps_ids;
            s->pieces = pieces;
            s->squares = squares;
            s->nps = sv->n;
            if (s->max_ply > book->max_system_ply) book->max_system_ply = s->max_ply;
            if (valid_n != i) book->systems[valid_n] = *s;
            valid_n++;
        }
        book->nsystems = valid_n;
        lp_chess_paths_free(&sq_paths);
        lp_chess_paths_free(&ps_paths);
        lp_chess_paths_free(&setup_paths);
    }

    book->max_plies = 48;
    book->ready = 1;
    if(book->stamped)lp_engine_chess_book_put(book);
    return book->n > 0 || book->nsystems > 0;
}

int lp_chess_opening_max_system_ply(void){
    OpeningBookCache *book = *lp_engine_chess_book_slot();
    return (book && book->ready && book->nsystems > 0) ? book->max_system_ply : 0;
}

const LpOpeningEntry *lp_chess_opening_at(const lp_id *position){
    OpeningBookCache *book=*lp_engine_chess_book_slot();
    if(!book)return NULL;
    if (!book->ready || !book->by_pos || !position) return NULL;
    int64_t slot = lp_idmap_find(book->by_pos, position);
    if (slot < 0) return NULL;
    return &book->entries[*(const int *)lp_idmap_at(book->by_pos, (size_t)slot)];
}

const LpOpeningEntry *lp_chess_opening_deepest(const lp_id *positions, size_t n, int *ply_out){
    OpeningBookCache *book=*lp_engine_chess_book_slot();
    if(!book)return NULL;
    if (!book->ready || !book->by_pos || !positions || !n) return NULL;
    size_t lim = n;
    for (size_t i = lim; i-- > 0;) {
        const LpOpeningEntry *e = lp_chess_opening_at(&positions[i]);
        if (e && (e->name[0] || e->eco[0])) {
            if (ply_out) *ply_out = (int)i;
            return e;
        }
    }
    return NULL;
}

static int system_matches_board(const LpOpeningSystem *s, const Bd *b){
    for (size_t k = 0; k < s->nps; k++) {
        if (b->sq[s->squares[k]] != s->pieces[k]) return 0;
    }
    return 1;
}

static int system_better(const LpOpeningSystem *cand, int cand_ply, const LpOpeningSystem *best, int best_ply){
    if (!best) return 1;
    if (cand->nps != best->nps) return cand->nps > best->nps;
    if (cand_ply != best_ply) return cand_ply > best_ply;
    if (cand->entry.stood != best->entry.stood) return cand->entry.stood > best->entry.stood;
    return cand->entry.rating > best->entry.rating;
}

const LpOpeningEntry *lp_chess_opening_deepest_boards(const lp_id *positions, const Bd *boards, size_t n, int *ply_out){
    int exact_ply = -1;
    const LpOpeningEntry *exact = lp_chess_opening_deepest(positions, n, &exact_ply);
    OpeningBookCache *book = *lp_engine_chess_book_slot();
    if (!book || !book->ready || !book->nsystems || !boards || n < 2) {
        if (ply_out) *ply_out = exact_ply;
        return exact;
    }
    const LpOpeningSystem *best = NULL;
    int best_ply = -1;
    for (size_t s = 0; s < book->nsystems; s++) {
        const LpOpeningSystem *sys = &book->systems[s];
        size_t lim = (size_t)sys->max_ply + 1 < n ? (size_t)sys->max_ply + 1 : n;
        for (size_t p = 1; p < lim; p++) {
            if (system_matches_board(sys, &boards[p])) {
                /* Earliest ply this system is completed; prefer over exact ECO only when completed deeper than exact. */
                if ((int)p > exact_ply && system_better(sys, (int)p, best, best_ply)) {
                    best = sys;
                    best_ply = (int)p;
                }
                break;
            }
        }
    }
    if (best) {
        if (ply_out) *ply_out = best_ply;
        return &best->entry;
    }
    if (ply_out) *ply_out = exact_ply;
    return exact;
}

static int path_contains_system(const lp_id *verts, size_t nv, const LpOpeningSystem *sys){
    for (size_t k = 0; k < sys->nps; k++) {
        int found = 0;
        for (size_t j = 0; j < nv; j++) {
            if (lp_id_eq(&verts[j], &sys->ps_ids[k])) { found = 1; break; }
        }
        if (!found) return 0;
    }
    return 1;
}

lp_idmap *lp_chess_opening_systems_batch(PGconn *pg, const lp_id *pos_ids, size_t npos){
    OpeningBookCache *book = *lp_engine_chess_book_slot();
    if (!pg || !book || !book->ready || !book->nsystems || !pos_ids || !npos) return NULL;
    lp_idmap *hits = lp_idmap_sized(sizeof(uint64_t));
    size_t nsys = book->nsystems < 64 ? book->nsystems : 64;
    Args pa = { 0 };
    for (size_t off = 0; off < npos; off += (size_t)DB_ID_WINDOW) {
        size_t chunk = npos - off < (size_t)DB_ID_WINDOW ? (npos - off) : (size_t)DB_ID_WINDOW;
        args_reset(&pa);
        arg_ids(&pa, pos_ids + off, chunk);
        arg_i16(&pa, 3);
        arg_i16(&pa, 3);
        char perr[128] = "";
        PGresult *q = db_call_try(pg, LP_SQL_CHESS_PATHS_TIER, &pa, perr, sizeof perr);
        if (q && PQresultStatus(q) == PGRES_TUPLES_OK) {
            int nr = PQntuples(q);
            for (int r = 0; r < nr; r++) {
                if (PQgetisnull(q, r, 0) || PQgetisnull(q, r, 1) || PQgetlength(q, r, 0) != 16) continue;
                const lp_id *eid = col_id(q, r, 0);
                const uint8_t *ewkb = (const uint8_t *)PQgetvalue(q, r, 1);
                size_t elen = (size_t)PQgetlength(q, r, 1);
                lp_id part[72];
                size_t np = lp_path_ids(ewkb, elen, part, 72);
                if (np < 4) continue;
                uint64_t mask = 0;
                for (size_t s = 0; s < nsys; s++) {
                    if (path_contains_system(part, np, &book->systems[s])) mask |= (UINT64_C(1) << s);
                }
                if (mask) {
                    bool fr = false;
                    size_t slot = lp_idmap_put(hits, eid, &fr);
                    *(uint64_t *)lp_idmap_at(hits, slot) = mask;
                }
            }
        }
        if (q) PQclear(q);
    }
    args_free(&pa);
    return hits;
}

const LpOpeningEntry *lp_chess_opening_deepest_with_hits(const lp_id *positions, size_t n, lp_idmap *sys_hits, int *ply_out){
    int exact_ply = -1;
    const LpOpeningEntry *exact = lp_chess_opening_deepest(positions, n, &exact_ply);
    OpeningBookCache *book = *lp_engine_chess_book_slot();
    if (!book || !book->ready || !book->nsystems || !sys_hits || !positions || n < 2) {
        if (ply_out) *ply_out = exact_ply;
        return exact;
    }
    size_t nsys = book->nsystems < 64 ? book->nsystems : 64;
    int first_ply[64];
    for (size_t s = 0; s < nsys; s++) first_ply[s] = -1;
    size_t lim = (size_t)book->max_system_ply + 1 < n ? (size_t)book->max_system_ply + 1 : n;
    for (size_t p = 1; p < lim; p++) {
        int64_t slot = lp_idmap_find(sys_hits, &positions[p]);
        if (slot < 0) continue;
        uint64_t mask = *(const uint64_t *)lp_idmap_at(sys_hits, (size_t)slot);
        while (mask) {
            unsigned s = (unsigned)__builtin_ctzll(mask);
            mask &= mask - 1;
            if (s < nsys && first_ply[s] < 0 && (int)p <= book->systems[s].max_ply) first_ply[s] = (int)p;
        }
    }
    const LpOpeningSystem *best = NULL;
    int best_ply = -1;
    for (size_t s = 0; s < nsys; s++) {
        if (first_ply[s] > exact_ply && system_better(&book->systems[s], first_ply[s], best, best_ply)) {
            best = &book->systems[s];
            best_ply = first_ply[s];
        }
    }
    if (best) {
        if (ply_out) *ply_out = best_ply;
        return &best->entry;
    }
    if (ply_out) *ply_out = exact_ply;
    return exact;
}


typedef struct { lp_id position, line, name, eco; int plies, has_line, has_name, has_eco, stood; lp_rating r; } Named;
typedef struct { int key; lp_id position; int plies; } Route;            /* a position at or before key's along a line */
typedef struct {
    Named *named; size_t nnamed; lp_idmap *at;    /* every named position the read reached; position -> its index */
    Route *routes; size_t nroutes, croutes;
    uint8_t *in_book;                             /* per key: held by a recorded line (excluding the requested line) */
    long self_claims;                             /* exact-position opening name/ECO claims on keys[0] */
    Reader *rd;
} Book;

static int predicates(lp_id *name, lp_id *eco){
    return lane_context && lp_text_id(lane_context, "opening name", 12, name) && lp_text_id(lane_context, "Encyclopaedia of Chess Openings code", 36, eco);
}
static int system_predicates(lp_id *sys_name, lp_id *sys_ply){
    return lane_context && lp_text_id(lane_context, "opening system name", 19, sys_name) && lp_text_id(lane_context, "opening system max ply", 22, sys_ply);
}
static void book_free(Book *b){
    free(b->named); if (b->at) lp_idmap_free(b->at); free(b->routes); free(b->in_book); if (b->rd) reader_free(b->rd);
    memset(b, 0, sizeof *b);
}
static void route_add(Book *b, int key, const lp_id *position, int plies){
    if (b->nroutes == b->croutes) { b->croutes = b->croutes ? b->croutes * 2 : 256; b->routes = realloc(b->routes, sizeof(Route) * b->croutes); }
    b->routes[b->nroutes++] = (Route){ key, *position, plies };
}
static const Named *named_of(const Book *b, const lp_id *position){
    int64_t slot = lp_idmap_find(b->at, position); return slot < 0 ? NULL : &b->named[*(int *)lp_idmap_at(b->at, (size_t)slot)];
}

/* Extract a pure board-state trajectory [P0, P1, ..., Pn] (n >= 2, said == 0 on every vertex, no Tier-0 leaf). */
static int line_run_of(const uint8_t *ewkb, size_t len, lp_id **out_ids){
    *out_ids = NULL;
    size_t nv = lp_path_vertices(ewkb, len, NULL, 0);
    if (!nv) return 0;
    lp_vertex *vx = malloc(sizeof(lp_vertex) * nv);
    lp_path_vertices(ewkb, len, vx, nv);
    size_t total = 0;
    for (size_t i = 0; i < nv; i++) {
        if (vx[i].said != 0 || lp_tier0_codepoint(T0, &vx[i].id) >= 0) { free(vx); return 0; }
        total += vx[i].run ? vx[i].run : 1;
    }
    if (total < 2 || total > INT_MAX) { free(vx); return 0; }
    lp_id *ids = malloc(sizeof(lp_id) * total);
    size_t at = 0;
    for (size_t i = 0; i < nv; i++) {
        uint32_t run = vx[i].run ? vx[i].run : 1;
        for (uint32_t k = 0; k < run; k++) ids[at++] = vx[i].id;
    }
    free(vx);
    *out_ids = ids;
    return (int)total;
}
static int is_position_path(const uint8_t *ewkb, size_t len){
    lp_id part[72];
    size_t n = lp_path_ids(ewkb, len, part, 72);
    if (n < 4 || n >= 72) return 0;
    for (size_t si = 1; si + 3 <= n; si++) {
        int64_t side = lp_tier0_codepoint(T0, &part[si]);
        if ((side == 'w' || side == 'b') && n - si <= 6) {
            for (size_t j = 0; j < si; j++)
                if (lp_tier0_codepoint(T0, &part[j]) >= 0) return 0;
            return 1;
        }
    }
    return 0;
}

/* keys: the positions asked about.
 *   routes == 0: own names alone (batch of games).
 *   routes == 1: single/few positions (chess_read_position) — bounded route sample through each non-start position.
 *   routes == 2: ordered single-game trajectory positions[0..nkeys-1] — uses the game's own prefixes plus bounded
 *                line membership on plies 1..nkeys-1 (never probing positions[0] or transferring unbounded lines).
 * exclude: a line that is not evidence of a book (the game's own, when it is recorded), or NULL. */
static int book_read(PGconn *pg, const lp_id *keys, int nkeys, int routes, const lp_id *exclude, Book *b){
    memset(b, 0, sizeof *b); lp_id name_predicate, eco_predicate, start_pos;
    if (!predicates(&name_predicate, &eco_predicate)) return 0;
    { Bd b0; lp_chess_board_start(&b0); lp_chess_id_position(&b0, &start_pos); }
    b->in_book = calloc((size_t)(nkeys ? nkeys : 1), 1); b->at = lp_idmap_sized(sizeof(int)); b->rd = reader_new(pg);
    int book_cached = lp_chess_opening_book_ensure(pg);
    for (int i = 0; i < nkeys; i++) route_add(b, i, &keys[i], -1);                          /* each position names itself */
    if (routes == 2 && nkeys > 1) {
        /* Every prefix along the game's own line is already a valid route to ply i. */
        for (int i = 0; i < nkeys; i++) {
            for (int p = 0; p <= i; p++) {
                if (!book_cached || lp_chess_opening_at(&keys[p]))
                    route_add(b, i, &keys[p], p);
            }
        }
        /* Bounded membership check on plies 1..nkeys-1 (skip start_pos at ply 0) for out_of_book_at and transpositions. */
        int nprobe = nkeys - 1;
        int cap = exclude ? 16 : 8;
        int nh = 0;
        int *hub = calloc((size_t)nprobe * 2, sizeof(int));
        Hold *h = holds_capped(pg, keys + 1, nprobe, cap, 0, 3, hub, &nh);
        for (int p = 0; p < nprobe; p++) {
            if (hub[2 * p + 1]) b->in_book[p + 1] = 1;
        }
        free(hub);
        for (int k = 0; k < nh; k++) {
            int p = h[k].src;
            if (p < 0 || p >= nprobe || (exclude && lp_id_eq(&h[k].entity, exclude))) continue;
            int key = p + 1;
            lp_id *ids = NULL; int n = line_run_of(h[k].path, (size_t)h[k].path_len, &ids);
            /* Accept non-claim trajectories [P0, P1, ..., Pn], and 1-ply [start_pos, P1] even when also a transition claim. */
            if (n >= 2 && (!h[k].claim || (n == 2 && lp_id_eq(&ids[0], &start_pos)))) {
                for (int j = 0; j < n; j++) if (lp_id_eq(&ids[j], &keys[key])) {
                    b->in_book[key] = 1;
                    for (int r = 0; r <= j; r++) {
                        if (!book_cached || lp_chess_opening_at(&ids[r]))
                            route_add(b, key, &ids[r], r);
                    }
                    break;
                }
            }
            free(ids);
        }
        holds_free(h, nh);
    } else if (routes == 1 && nkeys) {                                                      /* 1, 2: bounded lines through each non-start position */
        lp_vec(lp_id) probe = { 0 };
        lp_vec(int) probe_src = { 0 };
        for (int i = 0; i < nkeys; i++) {
            if (lp_id_eq(&keys[i], &start_pos)) continue;                                   /* no moves precede the initial position */
            lp_push(&probe, keys[i]);
            lp_push(&probe_src, i);
        }
        if (probe.n) {
            int nh = 0;
            int *hub = calloc(probe.n * 2, sizeof(int));
            Hold *h = holds_capped(pg, probe.v, (int)probe.n, 64, 0, 3, hub, &nh);
            for (size_t pi = 0; pi < probe.n; pi++) {
                if (hub[2 * pi + 1]) b->in_book[probe_src.v[pi]] = 1;
            }
            free(hub);
            for (int k = 0; k < nh; k++) {
                int pi = h[k].src;
                if (pi < 0 || (size_t)pi >= probe.n || (exclude && lp_id_eq(&h[k].entity, exclude))) continue;
                int key = probe_src.v[pi];
                lp_id *ids = NULL; int n = line_run_of(h[k].path, (size_t)h[k].path_len, &ids);
                /* Accept non-claim trajectories [P0, P1, ..., Pn], and 1-ply [start_pos, P1] even when also a transition claim. */
                if (n >= 2 && (!h[k].claim || (n == 2 && lp_id_eq(&ids[0], &start_pos)))) {
                    for (int j = 0; j < n; j++) if (lp_id_eq(&ids[j], &keys[key])) {
                        b->in_book[key] = 1;
                        for (int p = 0; p <= j; p++) {
                            if (!book_cached || lp_chess_opening_at(&ids[p]))
                                route_add(b, key, &ids[p], p);
                        }
                        break;
                    }
                }
                free(ids);
            }
            holds_free(h, nh);
        }
        lp_vec_free(&probe);
        lp_vec_free(&probe_src);
    }
    /* 3: the claims of every position reached, each position once */
    lp_idmap *seen = lp_idmap_new(); lp_vec(lp_id) wanted = { 0 };
    for (size_t i = 0; i < b->nroutes; i++) {
        if (book_cached && !lp_chess_opening_at(&b->routes[i].position)) continue;
        bool fresh; lp_idmap_put(seen, &b->routes[i].position, &fresh);
        if (fresh) lp_push(&wanted, b->routes[i].position);
    }
    lp_idmap_free(seen);
    lp_idmap *texts = lp_idmap_new(); size_t ncap = 0;
    if (wanted.n) {
        const lp_id preds[2] = { name_predicate, eco_predicate };
        for (int pi = 0; pi < 2; pi++) {
            int nh = 0;
            Hold *h = holds_both(pg, wanted.v, (int)wanted.n, &preds[pi], &nh);
            for (int k = 0; k < nh; k++) {
                lp_id part[3]; if (!h[k].claim || lp_path_ids(h[k].path, (size_t)h[k].path_len, part, 3) != 3) continue;
                if (h[k].src < 0 || (size_t)h[k].src >= wanted.n || !lp_id_eq(&part[0], &wanted.v[h[k].src])) continue;
                int is_name = (pi == 0) && lp_id_eq(&part[1], &name_predicate);
                int is_eco  = (pi == 1) && lp_id_eq(&part[1], &eco_predicate);
                if (!is_name && !is_eco) continue;
                if (nkeys > 0 && lp_id_eq(&part[0], &keys[0])) b->self_claims++;
                bool fresh; size_t slot = lp_idmap_put(b->at, &part[0], &fresh); int *index = lp_idmap_at(b->at, slot);
                if (fresh) { if (b->nnamed == ncap) { ncap = ncap ? ncap * 2 : 64; b->named = realloc(b->named, sizeof(Named) * ncap); }
                    memset(&b->named[b->nnamed], 0, sizeof(Named)); b->named[b->nnamed].position = part[0]; b->named[b->nnamed].plies = -1; *index = (int)b->nnamed++; }
                Named *n = &b->named[*index];
                /* a position two rows name: the name with the higher standing */
                if (is_name && (!n->has_name || (h[k].stood && (!n->stood || h[k].r.rating > n->r.rating)))) { n->name = part[2]; n->has_name = 1; n->stood = h[k].stood; n->r = h[k].r; }
                if (is_eco && !n->has_eco) { n->eco = part[2]; n->has_eco = 1; }
                lp_idmap_put(texts, &part[2], NULL);
            }
            holds_free(h, nh);
        }
    }
    lp_vec_free(&wanted);
    /* 4: each named position's own line, the shortest recorded line from start_pos ending in it. A one-move line [P0, P1]
     * is the same entity as the transition claim [P0, P1], so kinds=3 reads both claims and observations while requiring
     * ids[0] == start_pos excludes midgame [P_{k-1}, P_k] transitions. */
    if (b->nnamed) {
        lp_id *positions = malloc(sizeof(lp_id) * b->nnamed); for (size_t i = 0; i < b->nnamed; i++) positions[i] = b->named[i].position;
        int nh = 0;
        Hold *h = holds_endpoint(pg, positions, (int)b->nnamed, 64, 0, 3, 2, NULL, &nh);
        for (int k = 0; k < nh; k++) {
            if (h[k].src < 0 || (size_t)h[k].src >= b->nnamed) continue;
            Named *n = &b->named[h[k].src];
            lp_id *ids = NULL; int len = line_run_of(h[k].path, (size_t)h[k].path_len, &ids);
            if (len >= 2 && lp_id_eq(&ids[0], &start_pos) && lp_id_eq(&ids[len - 1], &n->position)
                && (!n->has_line || len - 1 < n->plies)) {
                n->line = h[k].entity; n->plies = len - 1; n->has_line = 1;
            }
            free(ids);
        }
        holds_free(h, nh); free(positions);
    }
    if (lp_idmap_count(texts)) reader_prefetch(b->rd, lp_idmap_keys(texts), lp_idmap_count(texts), 240);         /* 5 */
    lp_idmap_free(texts);
    return 1;
}

static void emit_text(lp_buf *o, Reader *rd, const lp_id *id, int has){
    if (!has) { lp_buf_cstr(o, "null"); return; }
    char *text = reader_text(rd, id, 240);
    lp_json_cstr(o, text ? text : "");
    free(text);
}
/* {line, name, eco, plies[, standing]}: line and plies its own line's, or the route's plies where none is recorded */
static void emit_opening(lp_buf *o, const Book *b, const Named *n, int route_plies, int standing){
    char hex[33];
    if (n->has_line) { lp_id_hex(&n->line, hex); lp_buf_fmt(o, "{\"line\":\"%s\",\"name\":", hex); } else lp_buf_cstr(o, "{\"line\":null,\"name\":");
    emit_text(o, b->rd, &n->name, n->has_name); lp_buf_cstr(o, ",\"eco\":"); emit_text(o, b->rd, &n->eco, n->has_eco);
    int plies = n->has_line ? n->plies : route_plies;
    if (plies >= 0) lp_buf_fmt(o, ",\"plies\":%d", plies); else lp_buf_cstr(o, ",\"plies\":null");
    if (!standing) { lp_buf_byte(o, '}'); return; }
    if (n->stood) lp_buf_fmt(o, ",\"standing\":{\"rating\":%.3f,\"deviation\":%.3f}}", n->r.rating, n->r.deviation);
    else lp_buf_cstr(o, ",\"standing\":null}");
}
typedef struct { const Named *n; int plies; } Shown;
static int shown_order(const void *a, const void *b){
    const Shown *x = a, *y = b; unsigned px = (unsigned)x->plies, py = (unsigned)y->plies;     /* -1: last */
    return px != py ? (px < py ? -1 : 1) : memcmp(&x->n->position, &y->n->position, 16);
}
static void emit_cached_opening_entry(lp_buf *o, const LpOpeningEntry *e, int route_plies, int standing){
    char hex[33];
    if (e->has_line) { lp_id_hex(&e->line, hex); lp_buf_fmt(o, "{\"line\":\"%s\",\"name\":", hex); }
    else lp_buf_cstr(o, "{\"line\":null,\"name\":");
    if (e->name[0]) lp_json_cstr(o, e->name); else lp_buf_cstr(o, "null");
    lp_buf_cstr(o, ",\"eco\":");
    if (e->eco[0]) lp_json_cstr(o, e->eco); else lp_buf_cstr(o, "null");
    int plies = e->has_line ? e->plies : route_plies;
    if (plies >= 0) lp_buf_fmt(o, ",\"plies\":%d", plies); else lp_buf_cstr(o, ",\"plies\":null");
    if (e->is_system) lp_buf_cstr(o, ",\"system\":true");
    if (!standing) { lp_buf_byte(o, '}'); return; }
    if (e->stood) lp_buf_fmt(o, ",\"standing\":{\"rating\":%.3f,\"deviation\":%.3f}}", e->rating, e->deviation);
    else lp_buf_cstr(o, ",\"standing\":null}");
}
/* The openings of key: each named position along its routes once, by plies ascending, plus optional matching systems. */
static void emit_openings_ex(lp_buf *o, const Book *b, int key, const Bd *board, uint64_t sys_mask, int ply){
    Shown *s = malloc(sizeof(Shown) * (b->nroutes ? b->nroutes : 1)); size_t n = 0; lp_idmap *once = lp_idmap_new();
    for (size_t i = 0; i < b->nroutes; i++) { if (b->routes[i].key != key) continue; const Named *named = named_of(b, &b->routes[i].position); if (!named) continue;
        bool fresh; lp_idmap_put(once, &named->position, &fresh); if (!fresh) continue;
        s[n++] = (Shown){ named, named->has_line ? named->plies : b->routes[i].plies }; }
    lp_sort(s, n, sizeof(Shown), shown_order);
    lp_buf_byte(o, '[');
    size_t emitted = 0;
    for (size_t i = 0; i < n; i++) { if (emitted++) lp_buf_byte(o, ','); emit_opening(o, b, s[i].n, s[i].plies, 1); }
    OpeningBookCache *book = *lp_engine_chess_book_slot();
    if (book && book->ready && book->nsystems && (board || sys_mask)) {
        size_t nsys = book->nsystems < 64 ? book->nsystems : 64;
        for (size_t si = 0; si < nsys; si++) {
            const LpOpeningSystem *sys = &book->systems[si];
            if (ply >= 0 && ply > sys->max_ply) continue;
            int hit = board ? system_matches_board(sys, board) : (int)((sys_mask >> si) & 1ULL);
            if (!hit) continue;
            int dup = 0;
            for (size_t i = 0; i < n && !dup; i++) {
                if (s[i].n->has_name) {
                    char *nt = reader_text(b->rd, &s[i].n->name, 240);
                    if (nt && !strcmp(nt, sys->entry.name)) dup = 1;
                    free(nt);
                }
            }
            for (size_t prev = 0; prev < si && !dup; prev++) {
                const LpOpeningSystem *ps = &book->systems[prev];
                if (ply >= 0 && ply > ps->max_ply) continue;
                int phit = board ? system_matches_board(ps, board) : (int)((sys_mask >> prev) & 1ULL);
                if (phit && !strcmp(ps->entry.name, sys->entry.name)) dup = 1;
            }
            if (dup) continue;
            if (emitted++) lp_buf_byte(o, ',');
            emit_cached_opening_entry(o, &sys->entry, ply, 1);
        }
    }
    lp_buf_byte(o, ']'); lp_idmap_free(once); free(s);
}
/* The deepest opening a game reaches: the named position latest along it. */
static void emit_deepest(lp_buf *o, const Book *b, const lp_id *positions, size_t n){
    for (size_t i = n; i-- > 0;) { const Named *named = named_of(b, &positions[i]); if (named) { emit_opening(o, b, named, (int)i, 0); return; } }
    lp_buf_cstr(o, "null");
}
static void db_unavailable(ChessDocument *c){
    chess_error(c, 503, "database", PQerrorMessage(c->pg));
}

/* POST /v1/chess_position {fen}: {position, openings: [{line, name, eco, plies, standing}], games}. An input that is
 * no position answers {error} (the web host's 400). */
void chess_read_position(ChessDocument *c, const lp_json *body){
    char fen[256]; lp_id position; Bd board;
    if (!lp_input_jstr(body, "fen", fen, sizeof fen) || !lp_chess_board_fen(&board, fen, strlen(fen), 0)
        || king_sq(&board, 0) < 0 || king_sq(&board, 1) < 0) { chess_error(c, 400, "fen: no position", NULL); return; }
    lp_chess_id_position(&board, &position);
    PGconn *pg = c->pg; if (!pg) { db_unavailable(c); return; }
    Book b; if (!book_read(pg, &position, 1, 1, NULL, &b)) { book_free(&b); chess_error(c, 500, "tier0", NULL); return; }
    long raw_claims = holds_count(pg, &position, 1, 1);
    long games = raw_claims > b.self_claims ? (raw_claims - b.self_claims) : 0;
    long book_lines = holds_count(pg, &position, 1, 0);
    char hex[33]; lp_id_hex(&position, hex); lp_buf o = { 0 };
    lp_buf_fmt(&o, "{\"position\":\"%s\",\"openings\":", hex); emit_openings_ex(&o, &b, 0, &board, 0, -1);
    lp_buf_fmt(&o, ",\"games\":%ld,\"book_lines\":%ld}", games, book_lines);
    book_free(&b); chess_result(c, 200, &o);
}

/* A game's positions, P0 first: its PGN (or bare movetext) read by the Engine's chess with the engine's own grammars,
 * or a recorded line's positions from its path. 0: it does not replay, or the ID is no recorded line. */
#include "ingest/structure.h"
#include <tree_sitter/api.h>
static const void *chess_grammar(const char *name){
    uint16_t id=grammar_id_for(name);
    TSParser *parser=id?lp_tls_parser(id):NULL;
    return parser?ts_parser_language(parser):NULL;
}

static size_t game_positions(PGconn *pg, const char *pgn, const lp_id *line_id, lp_id **out, Bd **boards_out, lp_id *line){
    *out = NULL;
    if (boards_out) *boards_out = NULL;
    if (pgn) {
        /* Each main-line SAN consumes at least one byte. One extra slot
         * accounts for the initial position, even with a FEN header. */
        size_t cap = strlen(pgn) + 1;
        lp_id *positions = *out = lp_alloc(cap * sizeof *positions);
        Bd *boards = boards_out ? (*boards_out = lp_alloc(cap * sizeof *boards)) : NULL;
        const void *full = chess_grammar("pgn"), *moves = chess_grammar("pgn_moves");
        size_t n = full ? lp_chess_pgn_boards(full, pgn, cap - 1, positions, boards, cap, line) : 0;
        if (!n && moves) n = lp_chess_pgn_boards(moves, pgn, cap - 1, positions, boards, cap, line);
        return n;
    }
    int np = 0; Hold *paths = paths_of(pg, line_id, 1, &np); size_t n = 0;
    if (np > 0) {
        if (is_position_path(paths[0].path, (size_t)paths[0].path_len)) {
            *out = lp_alloc(sizeof **out); (*out)[n++] = *line_id;
        } else {
            lp_id *ids = NULL; int len = line_run_of(paths[0].path, (size_t)paths[0].path_len, &ids);
            if (len > 0) {
                n = (size_t)len;
                *out = lp_alloc(n * sizeof **out);
                memcpy(*out, ids, n * sizeof **out);
            }
            free(ids);
        }
    }
    holds_free(paths, np); *line = *line_id; return n;
}

static void emit_cached_opening(lp_buf *o, const LpOpeningEntry *e, int route_plies){
    char hex[33];
    if (e->has_line) { lp_id_hex(&e->line, hex); lp_buf_fmt(o, "{\"line\":\"%s\",\"name\":", hex); }
    else lp_buf_cstr(o, "{\"line\":null,\"name\":");
    if (e->name[0]) lp_json_cstr(o, e->name); else lp_buf_cstr(o, "null");
    lp_buf_cstr(o, ",\"eco\":");
    if (e->eco[0]) lp_json_cstr(o, e->eco); else lp_buf_cstr(o, "null");
    int plies = e->has_line ? e->plies : route_plies;
    if (plies >= 0) lp_buf_fmt(o, ",\"plies\":%d", plies);
    else lp_buf_cstr(o, ",\"plies\":null");
    if (e->is_system) lp_buf_cstr(o, ",\"system\":true");
    lp_buf_byte(o, '}');
}

static void return_openings(ChessDocument *c, PGconn *pg, lp_id *all, Bd *all_boards, size_t total, size_t *count, size_t ngames){
    /* Fast path: resolve against the process-wide opening book index + partial-board systems. */
    if (total && lp_chess_opening_book_ensure(pg)) {
        lp_idmap *sys_hits = NULL;
        int max_sp = lp_chess_opening_max_system_ply();
        if (!all_boards && max_sp > 0) {
            lp_idmap *seen = lp_idmap_new();
            lp_vec(lp_id) cand = { 0 };
            size_t at = 0;
            for (size_t g = 0; g < ngames; g++) {
                if (count[g] > 1) {
                    int exact_ply = -1;
                    (void)lp_chess_opening_deepest(all + at, count[g], &exact_ply);
                    size_t lim = (size_t)max_sp + 1 < count[g] ? (size_t)max_sp + 1 : count[g];
                    size_t start = exact_ply >= 1 ? (size_t)exact_ply + 1 : 1;
                    for (size_t p = start; p < lim; p++) {
                        bool fr; lp_idmap_put(seen, &all[at + p], &fr);
                        if (fr) lp_push(&cand, all[at + p]);
                    }
                }
                at += count[g];
            }
            lp_idmap_free(seen);
            if (cand.n) sys_hits = lp_chess_opening_systems_batch(pg, cand.v, cand.n);
            lp_vec_free(&cand);
        }
        lp_buf out = { 0 }; size_t at = 0;
        lp_buf_byte(&out, '[');
        for (size_t g = 0; g < ngames; g++) {
            lp_buf_fmt(&out, "%s{\"deepest\":", g ? "," : "");
            int ply = -1;
            const LpOpeningEntry *e = NULL;
            if (count[g]) {
                e = all_boards ? lp_chess_opening_deepest_boards(all + at, all_boards + at, count[g], &ply)
                               : lp_chess_opening_deepest_with_hits(all + at, count[g], sys_hits, &ply);
            }
            if (e) emit_cached_opening(&out, e, ply);
            else lp_buf_cstr(&out, "null");
            lp_buf_byte(&out, '}');
            at += count[g];
        }
        lp_buf_byte(&out, ']');
        if (sys_hits) lp_idmap_free(sys_hits);
        lp_free(all); lp_free(all_boards); lp_free(count); chess_result(c, 200, &out);
        return;
    }
    lp_free(all_boards);
    /* The native book ABI addresses the combined positions by signed int. */
    if (total > INT_MAX) {
        lp_free(all); lp_free(count); chess_error(c,400,"position count exceeds book ordinal range",NULL); return;
    }
    Book b = {0};
    if (total && !book_read(pg,all,(int)total,0,NULL,&b)) {
        book_free(&b); lp_free(all); lp_free(count); chess_error(c,500,"tier0",NULL); return;
    }
    lp_buf out = {0}; size_t at = 0;
    lp_buf_byte(&out, '[');
    for (size_t g=0; g<ngames; g++) {
        lp_buf_fmt(&out,"%s{\"deepest\":",g ? "," : "");
        if (count[g]) emit_deepest(&out,&b,all+at,count[g]);
        else lp_buf_cstr(&out,"null");
        lp_buf_byte(&out, '}'); at += count[g];
    }
    lp_buf_byte(&out, ']');
    if (total) book_free(&b);
    lp_free(all); lp_free(count); chess_result(c,200,&out);
}

/* POST /v1/chess_game_openings {pgn} | {line} | {pgns: [...]} | {lines: [...]}: per game {line, plies: [{ply, position, openings}],
 * deepest, out_of_book_at}; for pgns/lines, [{deepest}] in their order (null where a game does not replay or line is unknown). */
void chess_read_game_openings(ChessDocument *c, const lp_json *body){
    int has_pgns  = lp_input_jvalue(body, "pgns") != NULL;
    int has_lines = lp_input_jvalue(body, "lines") != NULL;
    int has_pgn   = lp_input_jvalue(body, "pgn") != NULL;
    int has_line  = lp_input_jvalue(body, "line") != NULL;
    if (has_pgns + has_lines + has_pgn + has_line > 1) {
        chess_error(c, 400, "supply only one of pgn, line, pgns, or lines", NULL);
        return;
    }
    const char **list = NULL;
    size_t ngames = 0;
    if (has_lines || has_pgns) {
        ngames = lp_input_parse_str_array(body,has_lines ? "lines" : "pgns",&list);
        if (!ngames) { chess_error(c,400,"expected a non-empty array of games",NULL); return; }
    }
    PGconn *pg = c->pg; if (!pg) { lp_free(list); db_unavailable(c); return; }
    lp_vec(lp_id) batch = {0};
    if (has_lines) {
        lp_id *req = calloc(ngames ? ngames : 1, sizeof(lp_id));
        uint8_t *valid = calloc(ngames ? ngames : 1, 1);
        lp_idmap *uniq = lp_idmap_sized(sizeof(int));
        lp_id *qids = calloc(ngames ? ngames : 1, sizeof(lp_id));
        size_t nq = 0;
        for (size_t g = 0; g < ngames; g++) {
            if (list[g] && chess_valid_id(list[g])) {
                lp_id_unhex(list[g], &req[g]);
                valid[g] = 1;
                bool fr; size_t slot = lp_idmap_put(uniq, &req[g], &fr);
                if (fr) { *(int *)lp_idmap_at(uniq, slot) = -1; qids[nq++] = req[g]; }
            }
        }
        lp_free(list);
        /* Fast partition-pruned binary fetch of tier=4 line paths (fallback to paths_of for any tier=3 single-position ID). */
        lp_idmap *path_map = lp_idmap_sized(sizeof(int));
        uint8_t **raw_paths = NULL;
        size_t *raw_lens = NULL;
        size_t nraw = 0;
        if (nq) {
            Args pa = { 0 };
            arg_ids(&pa, qids, nq);
            arg_i16(&pa, 4);
            arg_i16(&pa, 4);
            char perr[128] = "";
            PGresult *q = db_call_try(pg, LP_SQL_CHESS_PATHS_TIER, &pa, perr, sizeof perr);
            args_free(&pa);
            if (q && PQresultStatus(q) == PGRES_TUPLES_OK) {
                int nr = PQntuples(q);
                raw_paths = calloc(nr ? (size_t)nr : 1, sizeof(uint8_t *));
                raw_lens  = calloc(nr ? (size_t)nr : 1, sizeof(size_t));
                for (int r = 0; r < nr; r++) {
                    if (PQgetisnull(q, r, 0) || PQgetisnull(q, r, 1) || PQgetlength(q, r, 0) != 16) continue;
                    lp_id eid = *col_id(q, r, 0);
                    bool fr; size_t slot = lp_idmap_put(path_map, &eid, &fr);
                    if (!fr) continue;
                    size_t plen = (size_t)PQgetlength(q, r, 1);
                    raw_paths[nraw] = malloc(plen ? plen : 1);
                    if (plen) memcpy(raw_paths[nraw], PQgetvalue(q, r, 1), plen);
                    raw_lens[nraw] = plen;
                    *(int *)lp_idmap_at(path_map, slot) = (int)nraw++;
                }
            }
            if (q) PQclear(q);
        }
        size_t *count = lp_zalloc(ngames * sizeof *count);
        size_t total = 0;
        for (size_t g = 0; g < ngames; g++) {
            if (!valid[g]) continue;
            int64_t pslot = lp_idmap_find(path_map, &req[g]);
            size_t n = 0;
            if (pslot >= 0) {
                int pi = *(const int *)lp_idmap_at(path_map, (size_t)pslot);
                lp_id *ids = NULL; int len = line_run_of(raw_paths[pi], raw_lens[pi], &ids);
                if (len > 0) {
                    n = (size_t)len;
                    lp_vec_reserve(&batch, batch.n + n);
                    memcpy(batch.v + batch.n, ids, n * sizeof *ids);
                    batch.n += n;
                }
                free(ids);
            } else {
                /* Single-position entity fallback (tier 3) */
                lp_push(&batch, req[g]); n = 1;
            }
            count[g] = n;
            total += n;
        }
        for (size_t i = 0; i < nraw; i++) free(raw_paths[i]);
        free(raw_paths); free(raw_lens);
        lp_idmap_free(path_map);
        lp_idmap_free(uniq); free(qids); free(req); free(valid);
        return_openings(c, pg, batch.v, NULL, total, count, ngames);
        return;
    }
    if (has_pgns) {
        size_t *count = lp_zalloc(ngames * sizeof *count);
        lp_vec(Bd) bbatch = { 0 };
        for (size_t g = 0; g < ngames; g++) {
            lp_id line, *positions;
            Bd *boards = NULL;
            count[g] = game_positions(pg, list[g], NULL, &positions, &boards, &line);
            if (count[g]) {
                lp_vec_reserve(&batch, batch.n + count[g]);
                memcpy(batch.v + batch.n, positions, count[g] * sizeof *positions);
                batch.n += count[g];
                lp_vec_reserve(&bbatch, bbatch.n + count[g]);
                memcpy(bbatch.v + bbatch.n, boards, count[g] * sizeof *boards);
                bbatch.n += count[g];
            }
            lp_free(positions);
            lp_free(boards);
        }
        lp_free(list);
        return_openings(c, pg, batch.v, bbatch.v, batch.n, count, ngames);
        return;
    }
    size_t cap = strlen(c->source) + 1; char *pgn = malloc(cap), idtext[64]; lp_id line_id, line, *positions = NULL; Bd *boards = NULL;
    size_t n = 0; int recorded = 0;
    if (lp_input_jstr(body, "pgn", pgn, cap)) n = game_positions(pg, pgn, NULL, &positions, &boards, &line);
    else if (lp_input_jstr(body, "line", idtext, sizeof idtext) && chess_valid_id(idtext)) { lp_id_unhex(idtext, &line_id); n = game_positions(pg, NULL, &line_id, &positions, NULL, &line); recorded = 1; }
    else { free(pgn); lp_free(positions); lp_free(boards); chess_error(c, 400, "pgn, line, pgns or lines", NULL); return; }
    free(pgn);
    if (!n) { lp_free(positions); lp_free(boards); chess_error(c, 400, "the game does not replay, or the line is no recorded line", NULL); return; }
    Book b; if (!book_read(pg, positions, (int)n, 2, recorded ? &line : NULL, &b)) { book_free(&b); lp_free(positions); lp_free(boards); chess_error(c, 500, "tier0", NULL); return; }
    lp_idmap *sys_hits = NULL;
    int max_sp = lp_chess_opening_max_system_ply();
    if (!boards && max_sp > 0 && n > 1) {
        size_t lim = (size_t)max_sp + 1 < n ? (size_t)max_sp + 1 : n;
        sys_hits = lp_chess_opening_systems_batch(pg, positions + 1, lim - 1);
    }
    long out = -1; for (size_t i = 1; i < n && out < 0; i++) if (!b.in_book[i]) out = (long)i;     /* the first ply no other recorded line reaches */
    char hex[33]; lp_id_hex(&line, hex); lp_buf o = { 0 };
    lp_buf_fmt(&o, "{\"line\":\"%s\",\"plies\":[", hex);
    for (size_t i = 0; i < n; i++) {
        uint64_t smask = 0;
        if (!boards && sys_hits && i > 0) {
            int64_t sl = lp_idmap_find(sys_hits, &positions[i]);
            if (sl >= 0) smask = *(const uint64_t *)lp_idmap_at(sys_hits, (size_t)sl);
        }
        lp_id_hex(&positions[i], hex);
        lp_buf_fmt(&o, "%s{\"ply\":%zu,\"position\":\"%s\",\"openings\":", i ? "," : "", i, hex);
        emit_openings_ex(&o, &b, (int)i, (boards && i > 0) ? &boards[i] : NULL, smask, (int)i);
        lp_buf_byte(&o, '}');
    }
    lp_buf_cstr(&o, "],\"deepest\":");
    int deep_ply = -1;
    const LpOpeningEntry *deep_sys = boards ? lp_chess_opening_deepest_boards(positions, boards, n, &deep_ply)
                                            : (sys_hits ? lp_chess_opening_deepest_with_hits(positions, n, sys_hits, &deep_ply) : NULL);
    int exact_ply = -1;
    for (size_t i = n; i-- > 0;) if (named_of(&b, &positions[i])) { exact_ply = (int)i; break; }
    if (deep_sys && deep_ply > exact_ply) emit_cached_opening(&o, deep_sys, deep_ply);
    else emit_deepest(&o, &b, positions, n);
    if (out >= 0) lp_buf_fmt(&o, ",\"out_of_book_at\":%ld}", out); else lp_buf_cstr(&o, ",\"out_of_book_at\":null}");
    if (sys_hits) lp_idmap_free(sys_hits);
    book_free(&b); lp_free(positions); lp_free(boards); chess_result(c, 200, &o);
}

/* ---- the tablebase: a position's verdict, its moves and its best-play line, read from the Syzygy tables
 *
 * A verdict is a deterministic read of the tables, never a record: the Engine's probe (chess_tablebase.c, in
 * laplace_engine_reader, the one implementation `laplace tablebase` runs) gives the position's win/draw/loss and
 * distance to zeroing, every legal move ranked by what it leaves (Fathom's root rule, best first) and the best-play line
 * to its end, each move with the ID of its [P, M, P'] transition, the claim a game that plays it records and the
 * claim the syzygy source records of its lines. The tables are those under $LAPLACE_SYZYGY, else
 * $LAPLACE_DATA/Games/Chess/syzygy, mapped as probes need them (a bounded cache). What the database holds of the
 * position is read beside it, in one containment probe: the claims that hold the position and the line's positions,
 * and of those the moves' and the line's transitions with their standings (recorded: null where none is recorded). */
#define TB_LINE 1024
static const char *const TB_WDL[5] = { "loss", "blessed loss", "draw", "cursed win", "win" };
static const char *tb_wdl_name(int wdl){
    return (wdl >= -2 && wdl <= 2) ? TB_WDL[wdl + 2] : "unknown";
}
typedef struct { int stood; lp_rating r; int64_t matches; } TbRecorded;
static void emit_recorded(lp_buf *o, lp_idmap *stood, const lp_id *claim){
    int64_t at = stood ? lp_idmap_find(stood, claim) : -1;
    if (at < 0) { lp_buf_cstr(o, ",\"recorded\":null"); return; }
    const TbRecorded *x = (const TbRecorded *)lp_idmap_at(stood, (size_t)at);
    if (x->stood) lp_buf_fmt(o, ",\"recorded\":{\"rating\":%.3f,\"deviation\":%.3f,\"matches\":%lld}", x->r.rating, x->r.deviation, (long long)x->matches);
    else lp_buf_cstr(o, ",\"recorded\":{\"rating\":null,\"deviation\":null,\"matches\":0}");
}
/* /v1/chess_tablebase {fen}: {position, tables, covered, wdl, dtz, moves: [{san, uci, position, claim, wdl, dtz,
 * value, zeroing, mate, recorded}], line: {id, result, plies: [{san, uci, position, claim, recorded}]} | null, claims,
 * database}. wdl and dtz are the side to move's (a move's: the mover's, of the position it makes; value the mover's
 * distance to zeroing through it); null where the tables do not cover the position (more pieces than they hold,
 * castling rights). claims: how many recorded claims hold the position. */
void chess_read_tablebase(ChessDocument *c, const lp_json *body){
    char fen[256]; if (!lp_input_jstr(body, "fen", fen, sizeof fen)) { chess_error(c, 400, "fen: no position", NULL); return; }
    LpTablebase *tb = lp_tablebase_shared();
    LpTbProbe *p = malloc(sizeof *p); int covered = lp_tablebase_probe_fen(tb, fen, strlen(fen), p);
    if (covered < 0) { free(p); chess_error(c, 400, "fen: no position", NULL); return; }
    LpTbPly *ply = malloc(sizeof(LpTbPly) * TB_LINE); lp_id line_id; char result[8] = ""; int plies = covered ? lp_tablebase_line_fen(tb, fen, strlen(fen), ply, TB_LINE, &line_id, result) : -1;
    /* Direct batched existence + standing probes on the exact move and best-play transition claim IDs. */
    PGconn *pg = c->pg; lp_idmap *stood = NULL; long claims = 0;
    if (pg) {
        claims = holds_count(pg, &p->position, 1, 1);
        stood = lp_idmap_sized(sizeof(TbRecorded));
        lp_idmap *wanted = lp_idmap_new();
        for (int i = 0; i < p->nmoves; i++) lp_idmap_put(wanted, &p->move[i].claim, NULL);
        for (int i = 0; i < plies; i++) lp_idmap_put(wanted, &ply[i].claim, NULL);
        size_t nw = lp_idmap_count(wanted);
        if (nw > 0) {
            const lp_id *wids = lp_idmap_keys(wanted);
            int np = 0;
            Hold *ph = paths_of(pg, wids, (int)nw, &np);
            for (int k = 0; k < np; k++) {
                TbRecorded rec = { 0 };
                *(TbRecorded *)lp_idmap_get(stood, &ph[k].entity, NULL) = rec;
            }
            holds_free(ph, np);
            lp_rating *ratings = calloc(nw, sizeof(lp_rating));
            int64_t *matches = calloc(nw, sizeof(int64_t));
            uint8_t *has = calloc(nw, 1);
            standings_ids_of(pg, wids, (int)nw, ratings, matches, has);
            for (size_t i = 0; i < nw; i++) {
                if (!has[i]) continue;
                TbRecorded *rec = (TbRecorded *)lp_idmap_get(stood, &wids[i], NULL);
                rec->stood = 1;
                rec->r = ratings[i];
                rec->matches = matches[i];
            }
            free(ratings); free(matches); free(has);
        }
        lp_idmap_free(wanted);
    }
    char hex[33]; lp_buf o = { 0 }; lp_id_hex(&p->position, hex);
    lp_buf_fmt(&o, "{\"position\":\"%s\",\"tables\":%s,\"covered\":%s,", hex, tb ? "true" : "false", covered ? "true" : "false");
    if (covered) lp_buf_fmt(&o, "\"wdl\":\"%s\",\"dtz\":%d", tb_wdl_name(p->wdl), p->dtz); else lp_buf_cstr(&o, "\"wdl\":null,\"dtz\":null");
    lp_buf_cstr(&o, ",\"moves\":[");
    for (int i = 0; i < p->nmoves; i++) { const LpTbMove *m = &p->move[i]; char ph[33], ch[33]; lp_id_hex(&m->position, ph); lp_id_hex(&m->claim, ch);
        lp_buf_fmt(&o, "%s{\"san\":\"%s\",\"uci\":\"%s\",\"position\":\"%s\",\"claim\":\"%s\",", i ? "," : "", m->san, m->uci, ph, ch);
        if (covered) lp_buf_fmt(&o, "\"wdl\":\"%s\",\"dtz\":%d,\"value\":%d,\"zeroing\":%s,\"mate\":%s", tb_wdl_name(m->wdl), m->dtz, m->value, m->zeroing ? "true" : "false", m->mate ? "true" : "false");
        else lp_buf_cstr(&o, "\"wdl\":null,\"dtz\":null,\"value\":null,\"zeroing\":null,\"mate\":null");
        emit_recorded(&o, stood, &m->claim); lp_buf_byte(&o, '}'); }
    lp_buf_cstr(&o, "],\"line\":");
    if (plies > 0) { lp_id_hex(&line_id, hex); lp_buf_fmt(&o, "{\"id\":\"%s\",\"result\":\"%s\",\"plies\":[", hex, result);
        for (int i = 0; i < plies; i++) { char ph[33], ch[33]; lp_id_hex(&ply[i].position, ph); lp_id_hex(&ply[i].claim, ch);
            lp_buf_fmt(&o, "%s{\"san\":\"%s\",\"uci\":\"%s\",\"position\":\"%s\",\"claim\":\"%s\"", i ? "," : "", ply[i].san, ply[i].uci, ph, ch);
            emit_recorded(&o, stood, &ply[i].claim); lp_buf_byte(&o, '}'); }
        lp_buf_cstr(&o, "]}"); }
    else lp_buf_cstr(&o, "null");
    if (pg) lp_buf_fmt(&o, ",\"claims\":%ld,\"database\":true}", claims); else lp_buf_cstr(&o, ",\"claims\":null,\"database\":false}");
    if (stood) lp_idmap_free(stood); free(ply); free(p);
    chess_result(c, 200, &o);
}

/* /v1/chess_play {fen?, moves?, variant?, movetime_ms?, depth?}: select a verified move via lp_chess_search. */
void chess_read_play(ChessDocument *c, const lp_json *body){
    const lp_json *doc=body;
    /* Reject unknown properties (additionalProperties: false). */
    uint32_t nkeys = lp_json_count(doc, LP_JSON_ROOT);
    for (uint32_t ki = 0; ki < nkeys; ki++) {
        const char *k = lp_json_key(doc, LP_JSON_ROOT, ki);
        if (!k || (strcmp(k, "fen") != 0 && strcmp(k, "moves") != 0 && strcmp(k, "variant") != 0 &&
                   strcmp(k, "movetime_ms") != 0 && strcmp(k, "depth") != 0)) {
            char msg[128];
            snprintf(msg, sizeof msg, "unknown property: %s", k ? k : "");
            chess_error(c, 400, msg, NULL);
            return;
        }
    }

    char fen_in[256] = "";
    char variant[64] = "Standard";
    size_t slen = 0;
    const char *fs = lp_json_string(doc, lp_json_get(doc, LP_JSON_ROOT, "fen"), &slen);
    if (fs && slen > 0) {
        if (slen >= sizeof fen_in || memchr(fs, 0, slen)) {
            chess_error(c, 400, "invalid FEN", NULL);
            return;
        }
        memcpy(fen_in, fs, slen);
        fen_in[slen] = 0;
    }
    const char *vs = lp_json_string(doc, lp_json_get(doc, LP_JSON_ROOT, "variant"), &slen);
    if (vs && slen > 0) {
        if (slen >= sizeof variant || memchr(vs, 0, slen)) {
            chess_error(c, 400, "unknown chess variant", NULL);
            return;
        }
        memcpy(variant, vs, slen);
        variant[slen] = 0;
    }

    const LpChessLaw *law = lp_chess_law_named(variant, strlen(variant));
    if (!law) {
        chess_error(c, 400, "unknown chess variant", variant);
        return;
    }

    Bd b;
    if (fen_in[0]) {
        if (!lp_chess_board_law_fen(&b, fen_in, strlen(fen_in), law)) {
            chess_error(c, 400, "invalid FEN", NULL);
            return;
        }
    } else {
        lp_chess_board_law_start(&b, law);
    }

    /* Optional moves array (UCI or SAN) applied in order before searching; track position hashes for repetition detection. */
    uint64_t hist_hashes[512];
    int n_hist = 0;
    hist_hashes[n_hist++] = lp_chess_board_hash(&b);
    uint32_t mnode = lp_json_get(doc, LP_JSON_ROOT, "moves");
    if (mnode != LP_JSON_NONE) {
        if (lp_json_kind(doc, mnode) != LP_JSON_ARRAY) {
            chess_error(c, 400, "moves must be an array of strings", NULL);
            return;
        }
        uint32_t nm = lp_json_count(doc, mnode);
        for (uint32_t mi = 0; mi < nm; mi++) {
            size_t ml = 0;
            const char *ms = lp_json_string(doc, lp_json_item(doc, mnode, mi), &ml);
            if (!ms || ml == 0 || ml >= 16 || memchr(ms, 0, ml)) {
                chess_error(c, 400, "invalid move token in moves[]", NULL);
                return;
            }
            char tok[16];
            memcpy(tok, ms, ml);
            tok[ml] = 0;
            Mv all[LP_CHESS_MOVES];
            int na = lp_chess_gen(&b, all);
            int idx = lp_chess_san_match(&b, tok, ml, all, na);
            if (idx < 0) {
                for (int i = 0; i < na; i++) {
                    char u[8];
                    if (lp_chess_move_uci(&all[i], &b, u) == 0 && !strcmp(u, tok)) { idx = i; break; }
                }
            }
            if (idx < 0) {
                chess_error(c, 400, "illegal move in moves[]", tok);
                return;
            }
            lp_chess_make(&b, &all[idx]);
            if (n_hist < 512) hist_hashes[n_hist++] = lp_chess_board_hash(&b);
        }
    }

    LpChessSearchPolicy pol = lp_chess_search_policy();
    uint32_t mt_node = lp_json_get(doc, LP_JSON_ROOT, "movetime_ms");
    if (mt_node != LP_JSON_NONE) {
        int64_t mv = 0;
        if (!lp_json_get_i64(doc, LP_JSON_ROOT, "movetime_ms", &mv) || mv < 50 || mv > 30000) {
            chess_error(c, 400, "movetime_ms must be an integer in 50..30000", NULL);
            return;
        }
        pol.max_wall_us = (uint64_t)mv * 1000ULL;
    } else {
        /* Untimed /v1/chess_play requests terminate strictly on deterministic
         * depth/node bounds, never wall-clock drift (Laplace-Engine#186). */
        pol.max_wall_us = 0;
    }
    uint32_t d_node = lp_json_get(doc, LP_JSON_ROOT, "depth");
    if (d_node != LP_JSON_NONE) {
        int64_t dv = 0;
        if (!lp_json_get_i64(doc, LP_JSON_ROOT, "depth", &dv) || dv < 1 || dv > 16) {
            chess_error(c, 400, "depth must be an integer in 1..16", NULL);
            return;
        }
        pol.max_depth = (int32_t)dv;
    }

    PGconn *pg = c->pg;
    if (!pg) {
        chess_error(c, 503, "database", PQerrorMessage(c->pg));
        return;
    }

    char cur_fen[LP_CHESS_FEN];
    lp_chess_fen_of(&b, cur_fen);
    LpChessSearchResult sr;
    memset(&sr, 0, sizeof sr);
    int rc = lp_chess_search_with_history(pg, cur_fen, variant, NULL, 0, 0,
                                          n_hist > 1 ? hist_hashes : NULL, n_hist > 1 ? (n_hist - 1) : 0,
                                          &pol, &sr);
    if (rc != 0 || !sr.best_uci[0]) {
        chess_error(c, 400, "no legal move or search failed", NULL);
        return;
    }

    Mv all[LP_CHESS_MOVES];
    int na = lp_chess_gen(&b, all);
    int applied = 0;
    for (int i = 0; i < na; i++) {
        char u[8];
        if (lp_chess_move_uci(&all[i], &b, u) == 0 && !strcmp(u, sr.best_uci)) {
            lp_chess_make(&b, &all[i]);
            applied = 1;
            break;
        }
    }
    if (!applied) {
        chess_error(c, 500, "search returned illegal move", sr.best_uci);
        return;
    }
    char next_fen[LP_CHESS_FEN];
    lp_chess_fen_of(&b, next_fen);
    lp_mask256 fm = lp_chess_board_form_mask(&b);
    char desc[1024]; lp_chess_form_mask_describe(&fm, desc, sizeof desc);
    char mhex[65];
    snprintf(mhex, sizeof mhex, "%016llx%016llx%016llx%016llx",
             (unsigned long long)fm.w[3], (unsigned long long)fm.w[2],
             (unsigned long long)fm.w[1], (unsigned long long)fm.w[0]);

    lp_buf o = { 0 };
    lp_buf_cstr(&o, "{\"bestmove_uci\":"); lp_json_cstr(&o, sr.best_uci);
    lp_buf_cstr(&o, ",\"bestmove_san\":"); lp_json_cstr(&o, sr.best_san[0] ? sr.best_san : sr.best_uci);
    lp_buf_cstr(&o, ",\"next_fen\":"); lp_json_cstr(&o, next_fen);
    lp_buf_fmt(&o, ",\"score_cp\":%d,\"depth\":%d,\"nodes\":%llu,\"wall_ms\":%llu,\"syzygy\":%s,\"mode\":",
               (int)sr.score_cp, (int)sr.depth_reached,
               (unsigned long long)sr.nodes_searched,
               (unsigned long long)(sr.wall_us / 1000ULL),
               sr.from_syzygy ? "true" : "false");
    lp_json_cstr(&o, sr.source[0] ? sr.source : "substrate");
    lp_buf_cstr(&o, ",\"form_mask\":"); lp_json_cstr(&o, mhex);
    lp_buf_cstr(&o, ",\"form_flags\":"); lp_json_cstr(&o, desc);
    lp_buf_byte(&o, '}');
    chess_result(c, 200, &o);
}
