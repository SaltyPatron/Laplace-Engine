/* Ordered narrative intersection over initial observations, lexical
 * neighborhoods and their testified ancestors. Curated predicate scopes
 * and signed obligations require explicit claims. */
#include "program_internal.h"
#include "program_endpoints.h"
#include <math.h>
#include <limits.h>
#include <unicode/uchar.h>

typedef struct { lp_id container, strongest; double strength; int distance; } DagVote;

typedef struct {
    lp_id  id;
    int    hits;
    double score;
    lp_vec(DagVote) votes;
    lp_id  ordered[2];
    int    distance[2];
} DagCand;

typedef struct {
    lp_id  parent;
    int    sent_dist;
} SibInfo;

typedef struct {
    lp_id  id;
    int    hits;
    double final_score;
    lp_id  best_container, corroboration;
} RankedDagCand;

static int cmp_ranked_dag_cand(const void *a, const void *b){
    const RankedDagCand *x = a, *y = b;
    if (x->final_score != y->final_score) return x->final_score > y->final_score ? -1 : 1;
    if (x->hits != y->hits) return x->hits > y->hits ? -1 : 1;
    return memcmp(x->id.b, y->id.b, sizeof x->id.b);
}

static void nbr_put_max(lp_idmap *m, const lp_id *id, double w){
    if (!m || !id || !(w > 0.0)) return;
    bool fresh = false;
    double *slot = lp_idmap_at(m, lp_idmap_put(m, id, &fresh));
    if (fresh || w > *slot) *slot = w;
}

/* Expand one secondary anchor into its selective in-language WordNet/CILI concept neighborhood.
 * Proper-noun individual anchors (winning role PROPN) stay exact (never expanded into generic
 * taxonomy classes like "city" or "person"). Open-class relational anchors expand up to 2
 * selectivity-gated taxonomy hops and weight every unwrapped surface word continuously by
 * substrate self-information (zero binary df cliff). */
static void build_single_anchor_neighborhood(State *st, const Field *fd, const lp_highway *hw,
                                             int occ, int is_propn_occ, lp_idmap *rel_nbr){
    const Firmware *fw = st->fw;
    double hop_keep = lp_clamp01(1.0 - fw->lambda);
    double max_bits = st->substrate_total > 1 ? log2((double)st->substrate_total + 1.0) : 28.0;
    double total_n = (double)(st->substrate_total > 1 ? st->substrate_total : 300000000LL);

    nbr_put_max(rel_nbr, &st->occ[occ], 1.0);
    if (st->has_occ_lower[occ]) nbr_put_max(rel_nbr, &st->occ_lower[occ], 0.98);

    /* Proper-noun individuals (e.g. "Paris") match only themselves, never taxonomy parents. */
    if (is_propn_occ) return;
    if (!st->nlang || !st->lexical.np || envelope_hit(st)) return;

    Bits occ_mask = {0};
    bit_set(st->pool, &occ_mask, occ);
    lp_idmap *syn_w = lp_idmap_sized(sizeof(double));

    /* 1. Harvest CILI synsets already resolved for this anchor in Field. */
    for (int z = 0; z < fd->n; z++) {
        const Cell *x = &fd->c[z];
        if (!(x->lexical_conf > 0.0) || !bit_count_and(&x->lexical_support, &occ_mask)) continue;
        lp_id sid = !lp_id_eq(&x->lexical_concept, &(lp_id){{0}}) ? x->lexical_concept : x->id;
        if (hw && lp_highway_contains(hw, &sid)) nbr_put_max(syn_w, &sid, hop_keep);
    }

    /* 2. If claim-saturated in initial holders, resolve its in-language senses directly. */
    if (lp_idmap_count(syn_w) == 0 && !lp_id_eq(&st->lexical.sense, &(lp_id){{0}}) && require_probes(st, 1)) {
        Ids okeys = {0};
        lp_push(&okeys, st->occ[occ]);
        if (st->has_occ_lower[occ]) lp_push(&okeys, st->occ_lower[occ]);
        EndpointRows sr = read_filtered_endpoints(st, okeys.v, (int)okeys.n, &st->lexical.sense, 1);
        lp_vec_free(&okeys);
        lp_idmap *tuples = lp_idmap_new();
        for (int r = 0; r < sr.n; r++) {
            if (!sr.rows[r].claim || !sr.rows[r].stood || !sr.rows[r].path || sr.rows[r].path_len <= 0) continue;
            lp_path pp = lp_path_of(sr.rows[r].path, (size_t)sr.rows[r].path_len);
            if (pp.n == 3) {
                lp_id tup = lp_path_id(pp, 2);
                lp_idmap_put(tuples, &tup, NULL);
            }
        }
        release_endpoint_rows(&sr);
        size_t nt = lp_idmap_count(tuples);
        if (nt > 0 && !envelope_hit(st)) {
            uint64_t rt0 = reader_trips(st->rd);
            reader_prefetch_direct(st->rd, lp_idmap_keys(tuples), nt);
            uint64_t rdt = reader_trips(st->rd) - rt0;
            st->trips += rdt; st->work.db_probes += rdt;
            lp_id parts[4];
            for (size_t i = 0; i < nt; i++) {
                const lp_id *tid = lp_idmap_key(tuples, i);
                if (reader_parts(st->rd, tid, parts, 4) != (size_t)st->lexical.np) continue;
                int lang_ok = 0;
                for (int y = 0; y < st->nlang && !lang_ok; y++)
                    lang_ok = lp_id_eq(&parts[st->lexical.lang], &st->lang[y]);
                if (!lang_ok) continue;
                const lp_id *cid = &parts[st->lexical.concept];
                if (!hw || lp_highway_contains(hw, cid)) nbr_put_max(syn_w, cid, hop_keep);
            }
        }
        lp_idmap_free(tuples);
    }

    size_t n_base = lp_idmap_count(syn_w);
    if (n_base == 0 || envelope_hit(st)) { lp_idmap_free(syn_w); return; }

    /* Match every resolved sense by grammatical role before following taxonomy edges. */
    Ids gen_rels = {0}, spec_rels = {0}, both_rels = {0};
    for (int i = 0; i < fw->ngeneralize_relation; i++) {
        lp_push(&gen_rels, fw->id.generalize[i]);
        lp_push(&both_rels, fw->id.generalize[i]);
    }
    for (int i = 0; i < fw->nspecialize_relation; i++) {
        lp_push(&spec_rels, fw->id.specialize[i]);
        lp_push(&both_rels, fw->id.specialize[i]);
    }

    Ids base_wave = {0};
    {
        const lp_id *bk = lp_idmap_keys(syn_w);
        size_t chk_n = n_base;
        lp_mask *bmasks = lp_zalloc(chk_n * sizeof *bmasks);
        LpPostingStats *bs = lp_zalloc(chk_n * sizeof *bs);
        const lp_bank *upos_bk = hw ? lp_highway_bank(hw, "upos") : NULL;
        int64_t occ_upos_slot = (upos_bk && !lp_id_eq(&st->role_read[occ], &(lp_id){{0}}))
            ? lp_highway_slot(hw, upos_bk->list, &st->role_read[occ]) : -1;
        if (require_probes(st, 1)) {
            posting_stats_of(st->pg, bk, (int)chk_n, bmasks, NULL, bs);
            st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)chk_n;
            /* Filter base synsets to match the prompt anchor's resolved UPOS (e.g. capital[NOUN]
             * excludes capital[ADJ]="principal/major" cross-POS sense drift). */
            for (size_t i = 0; i < chk_n; i++) {
                if (bs[i].df <= 0) continue;
                if (upos_bk && occ_upos_slot >= 0 && occ_upos_slot < 17) {
                    int any_upos = 0;
                    for (int s = 0; s < 17 && !any_upos; s++)
                        any_upos = lp_mask_has(bmasks[i], upos_bk, s);
                    if (any_upos && !lp_mask_has(bmasks[i], upos_bk, (int)occ_upos_slot)) {
                        *(double *)lp_idmap_at(syn_w, i) = 0.0;
                        continue;
                    }
                }
                lp_push(&base_wave, bk[i]);
            }
        }
        lp_free(bs);
        lp_free(bmasks);
    }

    /* 4. Directional Wu-Palmer sibling neighborhood (at most 1 UP to immediate parent, then
     *    strictly DOWN to co-hyponyms/siblings; NEVER climbs UP twice to grandparents like
     *    capital -> seat -> region!):
     *      Hop 1: base --generalize--> parent (into parent_wave + syn_w)
     *             base --specialize--> child  (into syn_w)
     *      Hop 2: parent_wave --specialize--> co-hyponym sibling (into syn_w) */
    Ids parent_wave = {0};
    if (base_wave.n > 0 && both_rels.n > 0 && require_probes(st, 1)) {
        EndpointRows tr = read_filtered_endpoints(st, base_wave.v, (int)base_wave.n, both_rels.v, (int)both_rels.n);
        lp_idmap *cand_parent = lp_idmap_new();
        lp_idmap *cand_child  = lp_idmap_new();
        for (int r = 0; r < tr.n; r++) {
            if (!tr.rows[r].claim || !tr.rows[r].stood || !tr.rows[r].path || tr.rows[r].path_len <= 0) continue;
            int s = tr.rows[r].src;
            if (s < 0 || (size_t)s >= base_wave.n) continue;
            lp_path pp = lp_path_of(tr.rows[r].path, (size_t)tr.rows[r].path_len);
            if (pp.n != 3) continue;
            lp_id p0 = lp_path_id(pp, 0), p1 = lp_path_id(pp, 1), p2 = lp_path_id(pp, 2);
            int is_gen = 0, is_spec = 0;
            for (size_t g = 0; g < gen_rels.n && !is_gen; g++) is_gen = lp_id_eq(&p1, &gen_rels.v[g]);
            for (size_t sp = 0; sp < spec_rels.n && !is_spec; sp++) is_spec = lp_id_eq(&p1, &spec_rels.v[sp]);
            if (is_gen && lp_id_eq(&p0, &base_wave.v[s])) {
                if (lp_idmap_find(syn_w, &p2) < 0 && (!hw || lp_highway_contains(hw, &p2)))
                    lp_idmap_put(cand_parent, &p2, NULL);
            } else if (is_spec && lp_id_eq(&p2, &base_wave.v[s])) {
                if (lp_idmap_find(syn_w, &p0) < 0 && (!hw || lp_highway_contains(hw, &p0)))
                    lp_idmap_put(cand_parent, &p0, NULL);
            } else if (is_spec && lp_id_eq(&p0, &base_wave.v[s])) {
                if (lp_idmap_find(syn_w, &p2) < 0 && (!hw || lp_highway_contains(hw, &p2)))
                    lp_idmap_put(cand_child, &p2, NULL);
            } else if (is_gen && lp_id_eq(&p2, &base_wave.v[s])) {
                if (lp_idmap_find(syn_w, &p0) < 0 && (!hw || lp_highway_contains(hw, &p0)))
                    lp_idmap_put(cand_child, &p0, NULL);
            }
        }
        release_endpoint_rows(&tr);

        double w_h1 = pow(hop_keep, 2.0);
        /* Endpoint order and posting frequency do not qualify a concept.
         * These are already witnessed, role-constrained taxonomy endpoints.
         * Transfer their distinct concepts once and weight the actual
         * in-language surface occurrences below. */
        for (size_t i=0;i<lp_idmap_count(cand_parent);i++) {
            const lp_id *id=lp_idmap_key(cand_parent,i);
            nbr_put_max(syn_w,id,w_h1);
            lp_push(&parent_wave,*id);
        }
        for (size_t i=0;i<lp_idmap_count(cand_child);i++)
            nbr_put_max(syn_w,lp_idmap_key(cand_child,i),w_h1);
        lp_idmap_free(cand_parent);
        lp_idmap_free(cand_child);
    }

    if (parent_wave.n > 0 && both_rels.n > 0 && require_probes(st, 1)) {
        EndpointRows tr2 = read_filtered_endpoints(st, parent_wave.v, (int)parent_wave.n, both_rels.v, (int)both_rels.n);
        lp_idmap *cand_sib = lp_idmap_new();
        for (int r = 0; r < tr2.n; r++) {
            if (!tr2.rows[r].claim || !tr2.rows[r].stood || !tr2.rows[r].path || tr2.rows[r].path_len <= 0) continue;
            int s = tr2.rows[r].src;
            if (s < 0 || (size_t)s >= parent_wave.n) continue;
            lp_path pp = lp_path_of(tr2.rows[r].path, (size_t)tr2.rows[r].path_len);
            if (pp.n != 3) continue;
            lp_id p0 = lp_path_id(pp, 0), p1 = lp_path_id(pp, 1), p2 = lp_path_id(pp, 2);
            int is_gen = 0, is_spec = 0;
            for (size_t g = 0; g < gen_rels.n && !is_gen; g++) is_gen = lp_id_eq(&p1, &gen_rels.v[g]);
            for (size_t sp = 0; sp < spec_rels.n && !is_spec; sp++) is_spec = lp_id_eq(&p1, &spec_rels.v[sp]);
            /* Strictly DOWNWARD from immediate parent (co-hyponyms only; never UP to grandparent). */
            lp_id sib = {{0}};
            if (is_spec && lp_id_eq(&p0, &parent_wave.v[s])) sib = p2;
            else if (is_gen && lp_id_eq(&p2, &parent_wave.v[s])) sib = p0;
            if (!lp_id_eq(&sib, &(lp_id){{0}}) && lp_idmap_find(syn_w, &sib) < 0 && (!hw || lp_highway_contains(hw, &sib)))
                lp_idmap_put(cand_sib, &sib, NULL);
        }
        release_endpoint_rows(&tr2);

        double w_h2 = pow(hop_keep, 3.0);
        for (size_t i=0;i<lp_idmap_count(cand_sib);i++)
            nbr_put_max(syn_w,lp_idmap_key(cand_sib,i),w_h2);
        lp_idmap_free(cand_sib);
    }
    lp_vec_free(&parent_wave);
    lp_vec_free(&base_wave);
    lp_vec_free(&both_rels);
    lp_vec_free(&spec_rels);
    lp_vec_free(&gen_rels);

    /* 5. Unwrap in-language surface words and weight continuously by substrate self-information
     *    (zero arbitrary df cliff: preserves content concepts like "friend" while crushing function words). */
    size_t nsyn = lp_idmap_count(syn_w);
    if (nsyn > 0 && require_probes(st, 1)) {
        Ids active_syns = {0};
        double *active_w = lp_alloc(nsyn * sizeof *active_w);
        for (size_t i = 0; i < nsyn; i++) {
            double sw = *(const double *)lp_idmap_at(syn_w, i);
            if (sw > 0.0) {
                active_w[active_syns.n] = sw;
                lp_push(&active_syns, *lp_idmap_key(syn_w, i));
            }
        }
        if (active_syns.n > 0) {
            LexicalRows lr = read_lexical_rows_langs(st, active_syns.v, (int)active_syns.n, st->lang, st->nlang);
            lp_idmap *cand_words = lp_idmap_sized(sizeof(double));
            for (int r = 0; r < lr.n; r++) {
                if (lr.rows[r].src < 0 || (size_t)lr.rows[r].src >= active_syns.n) continue;
                if (!lp_is_uax29_word_atom_id(&lr.rows[r].word)) continue;
                nbr_put_max(cand_words, &lr.rows[r].word, active_w[lr.rows[r].src]);
            }
            lp_free(lr.rows);
            size_t ncw = lp_idmap_count(cand_words);
            if (ncw > 0 && require_probes(st, 1)) {
                const lp_id *wk = lp_idmap_keys(cand_words);
                LpPostingStats *ws = lp_zalloc(ncw * sizeof *ws);
                posting_stats_of(st->pg, wk, (int)ncw, NULL, NULL, ws);
                st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)ncw;
                for (size_t i = 0; i < ncw; i++) {
                    if (ws[i].df <= 0) continue;
                    double ib = -log2(((double)ws[i].df + 1.0) / (total_n + 1.0));
                    double ifrac = max_bits > 0.0 ? lp_clamp01(ib / max_bits) : 0.5;
                    double sw = *(const double *)lp_idmap_at(cand_words, i);
                    nbr_put_max(rel_nbr, &wk[i], sw * ifrac);
                }
                lp_free(ws);
            }
            lp_idmap_free(cand_words);
        }
        lp_free(active_w);
        lp_vec_free(&active_syns);
    }
    lp_idmap_free(syn_w);
}

/* A direct interval carries its own attested path. For a sibling the
 * parent is the verified ordered bridge between pivot and evidence.
 * Prefer direct intervals, then nearer bridges and finally handle order.
 * Multiple siblings under the same parent give one corroboration. */
static void retain_ordered_container(DagCand *c,lp_id id,int distance){
    const lp_id zero={{0}};
    for (size_t i=0;i<2;i++) {
        if (lp_id_eq(&id,&c->ordered[i])) {
            if (distance>=c->distance[i]) return;
            c->ordered[i]=zero;
        }
    }
    for (size_t i=0;i<2;i++) {
        if (lp_id_eq(&c->ordered[i],&zero)) {
            c->ordered[i]=id; c->distance[i]=distance;
            return;
        }
        if (c->distance[i]<distance || (c->distance[i]==distance && lp_id_cmp(&c->ordered[i],&id)<0)) continue;
        lp_id displaced=c->ordered[i]; int prior=c->distance[i];
        c->ordered[i]=id; c->distance[i]=distance;
        id=displaced; distance=prior;
    }
}

/* Sibling reads are keyed by the sentence, not the parent. One parent
 * can recur nonconsecutively across transfers. Preserve its strongest
 * eligible occurrence and reduce distinct proofs in content order. */
static int dag_vote_order(const void *left,const void *right){
    const DagVote *a=left,*b=right;
    int key=lp_id_cmp(&a->container,&b->container);
    if (key) return key;
    if (a->strength!=b->strength) return a->strength>b->strength ? -1 : 1;
    if (a->distance!=b->distance) return a->distance<b->distance ? -1 : 1;
    return lp_id_cmp(&a->strongest,&b->strongest);
}
static void reduce_dag_votes(DagCand *dc,const LpForwardRequest *req){
    FILE *watch=NULL;
    if (req->read_only && req->receipt_out)
        for (int i=0;i<req->nwatch;i++) if (lp_id_eq(&dc->id,req->watch_ids+i)) {
            watch=req->receipt_out;
            break;
        }
    if (dc->votes.n>1) lp_sort(dc->votes.v,dc->votes.n,sizeof(DagVote),dag_vote_order);
    for (size_t i=0;i<dc->votes.n;i++) {
        const DagVote *v=dc->votes.v+i;
        if (i && lp_id_eq(&v->container,&dc->votes.v[i-1].container)) continue;
        if (watch) {
            char id[33],container[33],strongest[33];
            lp_id_hex(&dc->id,id); lp_id_hex(&v->container,container); lp_id_hex(&v->strongest,strongest);
            fprintf(watch,"{\"event\":\"dag_vote\",\"id\":\"%s\",\"container\":\"%s\","
                    "\"strongest\":\"%s\",\"distance\":%d,\"strength\":%.17g}\n",
                    id,container,strongest,v->distance,v->strength);
        }
        retain_ordered_container(dc,v->container,v->distance);
        dc->hits++;
        dc->score=lp_cond_parallel(dc->score,v->strength);
    }
    lp_vec_free(&dc->votes);
}

/* A surface can name a complete lexical operand. Keep the occurrence
 * address alongside its Merkle identity. A standing on the lexical claim
 * nominates the reading. Each narrative path must still contain its exact
 * ordered vertices, including separators and runs. */
typedef struct { int occ,begin,end; lp_id id; } DagPivot;

static DagPivot lexical_pivot(State *st, int occ, const Bits *anchors,
                              const Hold *rows, int nrows){
    DagPivot pivot={occ,occ,occ+1,st->occ[occ]};
    if (!st->span_addresses.n) return pivot;
    lp_idmap *lexical=lp_idmap_new();
    for (int i=0;i<nrows;i++) {
        const Hold *h=rows+i;
        if (!h->claim || !h->stood || !(h->r.rating>LP_GLICKO_RATING)) continue;
        lp_path path=lp_path_of(h->path,(size_t)h->path_len);
        if (path.n!=3 || lp_path_len(path)!=3) continue;
        lp_id rel=lp_path_id(path,1);
        if (!is_lexical_sense_rel(st,&rel)) continue;
        lp_id surface=lp_path_id(path,0);
        lp_idmap_put(lexical,&surface,NULL);
    }
    int width=1;
    for (size_t i=0;i<st->span_addresses.n;i++) {
        const SpanAddress *a=st->span_addresses.v+i;
        if (a->source!=LP_SPAN_WINDOW || a->begin>occ || a->end<=occ) continue;
        const PromptOperand *op=st->spans+a->slot;
        if (lp_idmap_find(lexical,&op->id)<0) continue;
        int covered=0;
        for (int k=a->begin;k<a->end;k++) covered+=bit_test(anchors,k);
        if (covered<=1 || covered==bit_count_and(anchors,anchors)) continue;
        if (covered>width || (covered==width && a->begin<pivot.begin)) {
            pivot=(DagPivot){occ,a->begin,a->end,op->id};
            width=covered;
        }
    }
    lp_idmap_free(lexical);
    return pivot;
}

static bool pivot_token(const State *st,const DagPivot *pivot,const lp_id *id){
    return lp_id_eq(id,&pivot->id) ||
        (pivot->end==pivot->begin+1 && st->has_occ_lower[pivot->occ] &&
         lp_id_eq(id,&st->occ_lower[pivot->occ]));
}

/* The occurrence can end exactly at the carrier boundary. No neighbor
 * is required. Native checks the packed path without expanding runs. */
static bool contains_pivot(const State *st, const DagPivot *pivot, lp_path path){
    if (pivot->end==pivot->begin+1) return true;
    bool boundary=false;
    return lp_path_follows_ex(path,st->occ+pivot->begin,(size_t)(pivot->end-pivot->begin),
                              NULL,NULL,NULL,0,&boundary)>0 || boundary;
}

/* Bind the pivot to the END of the exact interval. Component words stay
 * on the original path. Neither a second isolated occurrence of a component
 * nor another sentence supplies the pivot. */
static bool ends_pivot(const State *st,const DagPivot *pivot,lp_path path,size_t k,const lp_id *id){
    if (pivot->end==pivot->begin+1 || !lp_id_eq(id,st->occ+pivot->end-1)) return false;
    path.n=k+1;
    bool boundary=false;
    lp_path_follows_ex(path,st->occ+pivot->begin,(size_t)(pivot->end-pivot->begin),
                       NULL,NULL,NULL,0,&boundary);
    return boundary;
}

/* Score non-prompt content words within a bounded content-word gap of ALL secondary anchors'
 * CILI neighborhoods inside one narrative sentence path. Every secondary anchor `k = 0..n_other-1`
 * must match in this sentence (prevents 1-of-2 anchor leaks on 3-anchor prompts). */
static void score_segment(const State *st, const lp_id *container_id,
                          int sent_dist, const DagPivot *pivot, lp_idmap *const *rel_nbrs,
                          int n_other, lp_idmap *cands, const Ids *wbuf){
    if (wbuf->n < 3) return;
    size_t first = wbuf->n, last = 0;
    for (size_t i = 0; i < wbuf->n; i++) {
        if (pivot_token(st,pivot,&wbuf->v[i])) {
            if (i < first) first = i;
            last = i;
        }
    }
    if (!sent_dist && first == wbuf->n) return;
    Bits all_mask={0};
    for (int a=0;a<n_other;a++) bit_set(st->pool,&all_mask,a);
    const Firmware *fw = st->fw;
    double hop_keep = lp_clamp01(1.0 - fw->lambda);
    double tree_decay = pow(hop_keep, (double)sent_dist + (sent_dist > 0 ? 1.0 : 0.0));
    if (fw->window <= 0) return;
    size_t window = (size_t)fw->window;
    typedef struct { Bits mask; double weight; } Trigger;
    Trigger *trig = lp_zalloc(wbuf->n * sizeof *trig);
    Bits seen={0};
    for (size_t t = 0; t < wbuf->n; t++) {
        for (int a = 0; a < n_other; a++) {
            const double *rw = lp_idmap_lookup(rel_nbrs[a], &wbuf->v[t]);
            if (!rw || !(*rw > 0.0)) continue;
            bit_set(st->pool,&trig[t].mask,a);
            if (*rw > trig[t].weight) trig[t].weight = *rw;
        }
        bit_union(st->pool,&seen,&trig[t].mask);
    }
    if (!bit_equal(&seen,&all_mask)) { lp_free(trig); return; }

    for (size_t j = 0; j < wbuf->n; j++) {
        const lp_id *vid = &wbuf->v[j];
        if (lp_id_eq(vid,&pivot->id) || lp_id_eq(vid, &st->prompt) || lp_id_eq(vid, &st->handle)) continue;
        if (lp_idmap_find(st->occurrence_keys, vid) >= 0) continue;
        if (bit_any(&trig[j].mask)) continue;

        /* Inside a same-sentence window (`sent_dist == 0`), skip words fused immediately
         * adjacent to the pivot (e.g. "Sherlock Holmes", "Napoleon Bonaparte") or directly
         * coordinated with the pivot across a single conjunction (e.g. "Mars and Jupiter"). */
        if (sent_dist == 0) {
            int adj_piv = 0;
            if (j > 0) {
                adj_piv |= pivot_token(st,pivot,&wbuf->v[j - 1]);
            }
            if (j + 1 < wbuf->n) {
                adj_piv |= pivot_token(st,pivot,&wbuf->v[j + 1]);
            }
            if (adj_piv) continue;
        }

        /* Inspect just the two endpoint windows of each ordered interval.
         * No occurrence prefix or cross-direction union can satisfy a query. */
        double vote_w = 0.0;
        size_t best=0;
        for (int direction = 0; direction < 2; direction++) {
            if (!sent_dist && (direction ? last <= j : first >= j)) continue;
            size_t lo = direction ? j + 1 : (sent_dist ? 0 : first + 1);
            size_t hi = direction ? (sent_dist ? wbuf->n : last) : j;
            Bits covered={0};
            double strength = 0.0;
            size_t strongest=0;
            for (size_t t = lo; t < hi; t++) {
                if (t - lo >= window && hi - t > window) t = hi - window;
                if (!bit_any(&trig[t].mask)) continue;
                size_t gap = t < j ? j - t : t - j;
                if (!sent_dist) {
                    size_t to_pivot = direction ? last - t : t - first;
                    if (to_pivot < gap) gap = to_pivot;
                }
                if (gap > window) continue;
                bit_union(st->pool,&covered,&trig[t].mask);
                double w = trig[t].weight * tree_decay / (1.0 + 0.5 * (double)gap);
                if (w > strength) { strength=w; strongest=t; }
            }
            if (bit_equal(&covered,&all_mask) && strength > vote_w) { vote_w=strength; best=strongest; }
        }
        if (!(vote_w > 0.0)) continue;
        bool fresh = false;
        DagCand *dc = lp_idmap_at(cands, lp_idmap_put(cands, vid, &fresh));
        if (fresh) {
            memset(dc, 0, sizeof *dc);
            dc->id = *vid;
        }
        lp_push(&dc->votes,((DagVote){*container_id,wbuf->v[best],vote_w,sent_dist}));
    }
    lp_free(trig);
}

/* A tier is structural altitude. A single path can contain multiple
 * utterances. Never join a question to whatever happens to follow it. */
static void score_sentence_window(const State *st, lp_path path, const lp_id *container_id,
                                  int sent_dist, const DagPivot *pivot,
                                  lp_idmap *const *rel_nbrs, int n_other,
                                  lp_idmap *cands, Ids *wbuf, lp_idmap *word_atom_cache){
    if (path.n < 3 || n_other <= 0) return;
    wbuf->n = 0;
    for (size_t k = 0; k < path.n; k++) {
        lp_id vid = lp_path_id(path, k);
        if (!sent_dist && ends_pivot(st,pivot,path,k,&vid)) { lp_push(wbuf,pivot->id); continue; }
        int32_t cp = lp_tier0_codepoint(T0, &vid);
        if (cp >= 0 && u_hasBinaryProperty(cp, UCHAR_S_TERM)) {
            score_segment(st, container_id, sent_dist, pivot, rel_nbrs, n_other, cands, wbuf);
            wbuf->n = 0;
            continue;
        }
        bool fresh = false;
        uint32_t *is_w = lp_idmap_get(word_atom_cache, &vid, &fresh);
        if (fresh) *is_w = lp_is_uax29_word_atom_id(&vid);
        if (*is_w) lp_push(wbuf, vid);
    }
    score_segment(st, container_id, sent_dist, pivot, rel_nbrs, n_other, cands, wbuf);
}

/* Batch Glicko-2 UPOS check for Stage-E proper-noun candidates (script-agnostic, 1 PK probe).
 * Returns 1 in `is_true_propn[i]` iff `[cids[i], PROPN]` holds positive Glicko-2 standing
 * competitive with common-word UPOS tags (rejects capitalized common words like "bloody"). */
static void verify_propn_standings(State *st, const lp_highway *hw, const lp_id *cids,
                                   const lp_mask *cmasks, size_t n, uint8_t *is_true_propn){
    if (!n || !hw) return;
    const lp_bank *upos_bk = lp_highway_bank(hw, "upos");
    if (!upos_bk) return;
    const lp_tier0_record *r_propn = lp_highway_at(hw, upos_bk->list, LP_UPOS_SLOT_PROPN);
    const lp_tier0_record *r_noun  = lp_highway_at(hw, upos_bk->list, LP_UPOS_SLOT_NOUN);
    const lp_tier0_record *r_adj   = lp_highway_at(hw, upos_bk->list, LP_UPOS_SLOT_ADJ);
    const lp_tier0_record *r_verb  = lp_highway_at(hw, upos_bk->list, LP_UPOS_SLOT_VERB);
    if (!r_propn) return;

    lp_id tags[5];
    int tag_kind[5]; /* 0=PROPN, 1=NOUN, 2=ADJ/VERB, 3=ABBR */
    int ntags = 0;
    tags[ntags] = r_propn->id; tag_kind[ntags++] = 0;
    if (r_noun) { tags[ntags] = r_noun->id; tag_kind[ntags++] = 1; }
    if (r_adj)  { tags[ntags] = r_adj->id;  tag_kind[ntags++] = 2; }
    if (r_verb) { tags[ntags] = r_verb->id; tag_kind[ntags++] = 2; }
    if (st->fw && st->fw->nabbr_feature == 2 && !lp_id_eq(&st->fw->abbr_feature_id, &(lp_id){{0}})) {
        tags[ntags] = st->fw->abbr_feature_id;
        tag_kind[ntags++] = 3;
    }

    lp_id *pairs = lp_alloc(n * (size_t)ntags * sizeof *pairs);
    size_t *p_cand = lp_alloc(n * (size_t)ntags * sizeof *p_cand);
    int *p_tag = lp_alloc(n * (size_t)ntags * sizeof *p_tag);
    size_t np = 0;
    for (size_t i = 0; i < n; i++) {
        if (!lp_mask_has(cmasks[i], upos_bk, LP_UPOS_SLOT_PROPN)) continue;
        for (int t = 0; t < ntags; t++) {
            lp_id pr[2] = { cids[i], tags[t] };
            lp_id_compose(pr, 2, &pairs[np]);
            p_cand[np] = i;
            p_tag[np] = tag_kind[t];
            np++;
        }
    }
    if (np == 0 || !require_probes(st, 1)) {
        lp_free(p_tag); lp_free(p_cand); lp_free(pairs);
        return;
    }

    lp_rating *rats = lp_zalloc(np * sizeof *rats);
    uint8_t *rhas = lp_zalloc(np);
    standings_ids_of(st->pg, pairs, (int)np, rats, NULL, rhas);
    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)np;

    double *propn_c = lp_zalloc(n * sizeof *propn_c);
    double *noun_c  = lp_zalloc(n * sizeof *noun_c);
    double *non_n_c = lp_zalloc(n * sizeof *non_n_c);
    double *abbr_c  = lp_zalloc(n * sizeof *abbr_c);
    double k = st->fw->k > 0.0 ? st->fw->k : 2.0;
    for (size_t j = 0; j < np; j++) {
        if (!rhas[j] || !(rats[j].rating > LP_GLICKO_RATING)) continue;
        double cf = lp_confidence(&rats[j], k);
        size_t ci = p_cand[j];
        if (p_tag[j] == 0) {
            if (cf > propn_c[ci]) propn_c[ci] = cf;
        } else if (p_tag[j] == 1) {
            if (cf > noun_c[ci]) noun_c[ci] = cf;
        } else if (p_tag[j] == 3) {
            if (cf > abbr_c[ci]) abbr_c[ci] = cf;
        } else {
            if (cf > non_n_c[ci]) non_n_c[ci] = cf;
        }
    }
    /* WordNet has no PROPN tag and attests proper nouns (Watson, Paris, Sherlock) as NOUN at
     * higher lexicon trust (~0.54) than UD PROPN (~0.44). A verified proper noun therefore has
     * strong UD PROPN standing (>= 0.20), is not dominated by ADJ/VERB or Abbr=Yes honorifics
     * (Dr, Mr, Mrs, Prof, St), and has PROPN standing at least half its NOUN standing. */
    for (size_t i = 0; i < n; i++) {
        if (propn_c[i] >= 0.20 && propn_c[i] >= non_n_c[i] &&
            propn_c[i] >= 0.50 * noun_c[i] && abbr_c[i] < 0.50 * propn_c[i])
            is_true_propn[i] = 1;
    }
    lp_free(abbr_c); lp_free(non_n_c); lp_free(noun_c); lp_free(propn_c);
    lp_free(rhas); lp_free(rats);
    lp_free(p_tag); lp_free(p_cand); lp_free(pairs);
}

static int couple_operands(State *st,Field *fd,lp_idmap *probed,const Hold *rows,int nrows,
                           const LpForwardRequest *req,int *ancs,int n_anc,Bits anc_mask,
                           uint8_t *anc_is_propn,lp_idmap **rel_nbrs){
    FILE *receipt_out=req->receipt_out;
    const Firmware *fw=st->fw;
    const lp_highway *hw=lp_highway_map(NULL);
    double max_piv_bits=st->substrate_total>1 ? log2((double)st->substrate_total+1.0) : 28.0;
    int piv_idx = -1;
    int64_t best_df = INT64_MAX;
    int64_t fan_lim = (int64_t)fw->fan;
    int64_t max_piv_df = (int64_t)DB_ID_WINDOW;
    for (int k = 0; k < n_anc; k++) {
        if (!anc_is_propn[k]) continue;
        int o = ancs[k];
        int64_t d = st->df_exact[o] > 0 ? st->df_exact[o] : st->df[o];
        if (d <= 0 || d > max_piv_df) continue;
        double ib = st->info_bits[o] > 0.0 ? st->info_bits[o]
                  : (max_piv_bits > 0.0 ? max_piv_bits - log2((double)d + 1.0) : 0.0);
        double ifrac = max_piv_bits > 0.0 ? lp_clamp01(ib / max_piv_bits) : 0.5;
        if (ifrac >= 0.50 && d < best_df) {
            best_df = d;
            piv_idx = k;
        }
    }
    if (piv_idx < 0) return 0;
    int piv_occ = ancs[piv_idx];
    DagPivot pivot=lexical_pivot(st,piv_occ,&anc_mask,rows,nrows);

    /* Respect Plane-4 curated-schema negative evidence: if Plane 4 already resolved BOTH a
     * curated catalog entity for `piv_occ` (label_origin == 1, e.g. Mars=Q111) AND a canonical
     * primary-label (`fw->id.label_rel[0]`) catalog relation for a secondary anchor attested in
     * predicate slot v[1] of 3-part claims (e.g. capital=P36, NOT loose aliases like partner->P451),
     * and emitted zero answers, then the structured graph proved no [Entity, Predicate, ?] claim
     * exists — do not override with Plane-2 proximity. */
    if (fw->nlabel_predicate > 0) {
        int piv_has_cat = 0;
        Ids rel_cat_id = {0}, rel_cat_cl = {0};
        for (int z = 0; z < fd->n; z++) {
            const Cell *x = &fd->c[z];
            if (x->label_origin != 1) continue;
            if (bit_test(&x->label_support, piv_occ)) piv_has_cat = 1;
            for (int k = 0; k < n_anc; k++) {
                if ((ancs[k]<pivot.begin || ancs[k]>=pivot.end) && bit_test(&x->label_support, ancs[k])) {
                    if (!lp_id_eq(&x->label_claim, &(lp_id){{0}})) {
                        lp_push(&rel_cat_id, x->id);
                        lp_push(&rel_cat_cl, x->label_claim);
                    }
                    break;
                }
            }
        }
        Ids primary_rel_cat = {0};
        if (piv_has_cat && rel_cat_cl.n > 0 && require_probes(st, 1)) {
            uint64_t rt0 = reader_trips(st->rd);
            reader_prefetch_direct(st->rd, rel_cat_cl.v, rel_cat_cl.n);
            uint64_t rdt = reader_trips(st->rd) - rt0;
            st->trips += rdt; st->work.db_probes += rdt;
            lp_id cparts[4];
            for (size_t i = 0; i < rel_cat_cl.n; i++) {
                if (reader_parts(st->rd, &rel_cat_cl.v[i], cparts, 4) == 3u &&
                    lp_id_eq(&cparts[1], &fw->id.label_rel[0])) {
                    lp_push(&primary_rel_cat, rel_cat_id.v[i]);
                }
            }
        }
        int curated_schema_neg = 0;
        if (piv_has_cat && primary_rel_cat.n > 0 && require_probes(st, 1)) {
            int16_t bits[1] = { LP_KIND_CLAIM };
            Args ca = {0};
            arg_ids(&ca, primary_rel_cat.v, primary_rel_cat.n);
            arg_i64(&ca, 1);
            arg_i16_array(&ca, bits, 1u);
            arg_ids(&ca, NULL, 0);
            arg_i16(&ca, 0); /* dir=0: inspect all slots; only=primary_rel_cat filters strictly v[1] */
            arg_ids(&ca, primary_rel_cat.v, primary_rel_cat.n);
            arg_i64(&ca, 3);
            arg_null(&ca);
            PGresult *q_pred = call_st(st, LP_SQL_CLAIMS_EACH_FULL, &ca);
            args_free(&ca);
            if (q_pred) {
                if (PQntuples(q_pred) > 0) curated_schema_neg = 1;
                PQclear(q_pred);
            }
        }
        lp_vec_free(&primary_rel_cat);
        lp_vec_free(&rel_cat_cl);
        lp_vec_free(&rel_cat_id);
        if (curated_schema_neg) return 0;
    }

    int64_t piv_src = lp_idmap_find(probed, &st->occ[piv_occ]);
    if (piv_src < 0 && st->has_occ_lower[piv_occ]) piv_src = lp_idmap_find(probed, &st->occ_lower[piv_occ]);
    if (piv_src < 0) return 0;

    /* Collect pivot's Tier-2 narrative observation rows already in RAM; if the
     * selective pivot exceeded initial_holders' per-key observation fan cap,
     * fetch a single bounded observation slice for this one pivot (1 DB probe). */
    const Hold *piv_src_rows = rows;
    int piv_src_nrows = nrows;
    int piv_match_src = (int)piv_src;
    Hold *piv_extra = NULL;
    int n_piv_extra = 0;
    int have_ram_t2 = 0;
    for (int r = 0; r < nrows && !have_ram_t2; r++) {
        if (!rows[r].claim && rows[r].src == (int)piv_src && rows[r].tier == 2 &&
            rows[r].path && rows[r].path_len > 0)
            have_ram_t2 = 1;
    }
    if (!have_ram_t2 && best_df > fan_lim && require_probes(st, 1)) {
        int obs_cap = (int)(best_df + 256LL);
        if (obs_cap > (int)max_piv_df) obs_cap = (int)max_piv_df;
        int piv_hub[2] = { 0, 0 };
        piv_extra = holds_capped_scoped(st->pg, &st->occ[piv_occ], 1, obs_cap, 0, 2,
                                        st->witness_scope, st->nwitness_scope, st->witness_scoped,
                                        piv_hub, &n_piv_extra);
        st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)n_piv_extra;
        if (piv_extra && n_piv_extra > 0) {
            piv_src_rows = piv_extra;
            piv_src_nrows = n_piv_extra;
            piv_match_src = 0;
        }
    }

    lp_idmap *piv_t2_set = lp_idmap_new();
    lp_idmap *adj_counts = lp_idmap_new();
    lp_idmap *co_counts  = lp_idmap_new();
    lp_idmap *word_atom_cache = lp_idmap_new();
    int *piv_row_idx = lp_alloc((size_t)(piv_src_nrows > 0 ? piv_src_nrows : 1) * sizeof *piv_row_idx);
    int n_piv_rows = 0;
    Ids wbuf = {0};

    for (int r = 0; r < piv_src_nrows; r++) {
        if (piv_src_rows[r].claim || piv_src_rows[r].src != piv_match_src || piv_src_rows[r].tier != 2 ||
            !piv_src_rows[r].path || piv_src_rows[r].path_len <= 0)
            continue;
        if (lp_id_eq(&piv_src_rows[r].entity, &st->prompt) ||
            lp_is_internal_metadata_path(st->c, piv_src_rows[r].path, (size_t)piv_src_rows[r].path_len))
            continue;
        if (!contains_pivot(st,&pivot,lp_path_of(piv_src_rows[r].path,(size_t)piv_src_rows[r].path_len))) continue;
        bool fresh = false;
        lp_idmap_put(piv_t2_set, &piv_src_rows[r].entity, &fresh);
        if (!fresh) continue;
        piv_row_idx[n_piv_rows++] = r;
    }
    lp_program_testimony_paths(st,piv_t2_set);
    int kept_pivots=0;
    for (int i=0;i<n_piv_rows;i++) {
        int r=piv_row_idx[i];
        if (lp_idmap_find(piv_t2_set,&piv_src_rows[r].entity)<0) continue;
        piv_row_idx[kept_pivots++]=r;
        lp_path p = lp_path_of(piv_src_rows[r].path, (size_t)piv_src_rows[r].path_len);
        wbuf.n = 0;
        for (size_t k = 0; k < p.n; k++) {
            lp_id vid = lp_path_id(p, k);
            if (ends_pivot(st,&pivot,p,k,&vid)) { lp_push(&wbuf,pivot.id); continue; }
            bool wf = false;
            uint32_t *is_w = lp_idmap_get(word_atom_cache, &vid, &wf);
            if (wf) *is_w = lp_is_uax29_word_atom_id(&vid);
            if (*is_w) lp_push(&wbuf, vid);
        }
        /* Per-sentence unique word co-occurrence + immediate pivot-adjacency counts. */
        for (size_t j = 0; j < wbuf.n; j++) {
            int seen_before = 0;
            for (size_t q = 0; q < j && !seen_before; q++)
                seen_before = lp_id_eq(&wbuf.v[q], &wbuf.v[j]);
            if (!seen_before) {
                bool cf = false;
                (*lp_idmap_value(co_counts, lp_idmap_put(co_counts, &wbuf.v[j], &cf)))++;
            }
            int is_piv = pivot_token(st,&pivot,&wbuf.v[j]);
            if (!is_piv) continue;
            if (j > 0) {
                bool af = false;
                (*lp_idmap_value(adj_counts, lp_idmap_put(adj_counts, &wbuf.v[j - 1], &af)))++;
            }
            if (j + 1 < wbuf.n) {
                bool af = false;
                (*lp_idmap_value(adj_counts, lp_idmap_put(adj_counts, &wbuf.v[j + 1], &af)))++;
            }
        }
    }

    n_piv_rows=kept_pivots;
    if (n_piv_rows == 0) {
        if (piv_extra) holds_free(piv_extra, n_piv_extra);
        lp_vec_free(&wbuf); lp_free(piv_row_idx);
        lp_idmap_free(word_atom_cache); lp_idmap_free(co_counts);
        lp_idmap_free(adj_counts); lp_idmap_free(piv_t2_set);
        return 0;
    }

    /* Build per-anchor CILI concept neighborhoods (1 map per secondary anchor). */
    int n_other=0;
    size_t n_rel_nbr_total=0;
    for (int k=0;k<n_anc;k++) {
        if (ancs[k]>=pivot.begin && ancs[k]<pivot.end) continue;
        lp_idmap *neighbors=lp_idmap_sized(sizeof(double));
        rel_nbrs[n_other++]=neighbors;
        build_single_anchor_neighborhood(st,fd,hw,ancs[k],anc_is_propn[k],neighbors);
        n_rel_nbr_total+=lp_idmap_count(neighbors);
    }
    if (n_rel_nbr_total == 0 || envelope_hit(st)) {
        if (piv_extra) holds_free(piv_extra, n_piv_extra);
        for (int a = 0; a < n_other; a++) lp_idmap_free(rel_nbrs[a]);
        lp_vec_free(&wbuf); lp_free(piv_row_idx);
        lp_idmap_free(word_atom_cache); lp_idmap_free(co_counts);
        lp_idmap_free(adj_counts); lp_idmap_free(piv_t2_set);
        return 0;
    }

    lp_idmap *cands = lp_idmap_sized(sizeof(DagCand));

    /* Stage A: Scan all pivot Tier-2 sentences already in RAM (0 DB trips, sent_dist = 0). */
    for (int pi = 0; pi < n_piv_rows; pi++) {
        const Hold *row = &piv_src_rows[piv_row_idx[pi]];
        lp_path p = lp_path_of(row->path, (size_t)row->path_len);
        score_sentence_window(st, p, &row->entity, 0, &pivot, rel_nbrs, n_other, cands, &wbuf, word_atom_cache);
    }

    /* Stage B: Asymmetric Merkle DAG upward climb strictly from pivot's Tier-2 sentences
     * via zero-SPI `laplace_above` across user-firmware `take constituents` depth. */
    size_t n_above_parents = 0, n_sibs = 0;
    int constituent_depth = firmware_take_count(fw, FW_TAKE_CONSTITUENTS, 2);
    if (constituent_depth > 0 && require_probes(st, 1)) {
        size_t n_seed_t2 = lp_idmap_count(piv_t2_set);
        int64_t above_cap = (int64_t)fw->fan;

        Args a = {0};
        arg_ids(&a, lp_idmap_keys(piv_t2_set), n_seed_t2);
        arg_i32(&a, constituent_depth);
        arg_i64(&a, above_cap);
        PGresult *q_up = call_st(st, LP_SQL_ABOVE, &a);
        args_free(&a);

        int max_climb_tier = 2 + constituent_depth + 1;
        lp_idmap *par_ids = lp_idmap_new();
        for (int r = 0; r < PQntuples(q_up); r++) {
            int tier = col_i16(q_up, r, 1);
            if (tier < 3 || tier > max_climb_tier) continue;
            lp_idmap_put(par_ids, col_id(q_up, r, 0), NULL);
        }
        PQclear(q_up);
        lp_program_testimony_paths(st,par_ids);
        n_above_parents = lp_idmap_count(par_ids);

        /* Stage C: Batch-unpack parent paths, discarding claim/tuple wrappers,
         * and collect bounded sibling sentences (ordinal ± window). */
        lp_idmap *sib_map = lp_idmap_sized(sizeof(SibInfo));
        if (n_above_parents > 0 && require_probes(st, 1)) {
            Args pa = {0};
            arg_ids(&pa, lp_idmap_keys(par_ids), n_above_parents);
            PGresult *q_par = call_st(st, LP_SQL_PHYSICALITY_BATCH, &pa);
            args_free(&pa);
            int win = fw->window;

            for (int r = 0; r < PQntuples(q_par); r++) {
                if (PQgetisnull(q_par, r, 1) || PQgetisnull(q_par, r, 2)) continue;
                uint64_t pmask = (uint64_t)col_i64(q_par, r, 2);
                if (pmask & ((UINT64_C(1) << LP_KIND_CLAIM) | (UINT64_C(1) << LP_KIND_TUPLE))) continue;
                const uint8_t *raw = (const uint8_t *)PQgetvalue(q_par, r, 1);
                size_t raw_len = (size_t)PQgetlength(q_par, r, 1);
                if (lp_is_internal_metadata_path(st->c, raw, raw_len)) continue;
                lp_id par_ent = *col_id(q_par, r, 0);
                lp_path pp = lp_path_of(raw, raw_len);
                if (pp.n < 2) continue;

                for (size_t k = 0; k < pp.n; k++) {
                    lp_id cid = lp_path_id(pp, k);
                    if (lp_idmap_find(piv_t2_set, &cid) < 0) continue;
                    size_t lo = k > (size_t)win ? k - (size_t)win : 0u;
                    size_t hi = k + (size_t)win < pp.n ? k + (size_t)win : (pp.n - 1u);
                    for (size_t j = lo; j <= hi; j++) {
                        if (j == k) continue;
                        lp_id sid = lp_path_id(pp, j);
                        if (lp_tier0_codepoint(T0, &sid) >= 0) continue;
                        if (lp_idmap_find(piv_t2_set, &sid) >= 0) continue;
                        int sd = (int)(j > k ? (j - k) : (k - j));
                        bool sf = false;
                        SibInfo *si = lp_idmap_at(sib_map, lp_idmap_put(sib_map, &sid, &sf));
                        if (sf || sd < si->sent_dist || (sd == si->sent_dist &&
                            memcmp(par_ent.b, si->parent.b, sizeof par_ent.b) < 0)) {
                            si->parent = par_ent;
                            si->sent_dist = sd;
                        }
                    }
                }
            }
            PQclear(q_par);
        }
        lp_idmap_free(par_ids);

        /* Stage D: Batch-unpack bounded sibling sentences and score relational concordance. */
        n_sibs = lp_idmap_count(sib_map);
        if (n_sibs > 0 && require_probes(st, 1)) {
            Args sa = {0};
            arg_ids(&sa, lp_idmap_keys(sib_map), n_sibs);
            PGresult *q_sib = call_st(st, LP_SQL_PHYSICALITY_BATCH, &sa);
            args_free(&sa);
            for (int r = 0; r < PQntuples(q_sib); r++) {
                if (PQgetisnull(q_sib, r, 1) || PQgetisnull(q_sib, r, 2)) continue;
                uint64_t smask = (uint64_t)col_i64(q_sib, r, 2);
                if (smask & ((UINT64_C(1) << LP_KIND_CLAIM) | (UINT64_C(1) << LP_KIND_TUPLE))) continue;
                lp_id sib_ent = *col_id(q_sib, r, 0);
                const SibInfo *si = lp_idmap_lookup(sib_map, &sib_ent);
                if (!si) continue;
                const uint8_t *raw = (const uint8_t *)PQgetvalue(q_sib, r, 1);
                size_t raw_len = (size_t)PQgetlength(q_sib, r, 1);
                if (lp_is_internal_metadata_path(st->c, raw, raw_len)) continue;
                lp_path sp = lp_path_of(raw, raw_len);
                score_sentence_window(st, sp, &si->parent, si->sent_dist, &pivot, rel_nbrs, n_other, cands, &wbuf, word_atom_cache);
            }
            PQclear(q_sib);
        }
        lp_idmap_free(sib_map);
    }

    /* Stage E: Strict multi-container corroboration, conditional compound-name rejection,
     * self-information filter, and Glicko-2 UPOS verification. */
    size_t nc = lp_idmap_count(cands);
    for (size_t i=0;i<nc;i++) reduce_dag_votes(lp_idmap_at(cands,i),req);
    int added = 0;
    lp_id top_id = {{0}};
    int top_hits = 0;
    double top_score = 0.0;

    if (receipt_out && req->read_only) for (int i=0;i<req->nwatch;i++) {
        const lp_id *id=req->watch_ids+i;
        const DagCand *dc=lp_idmap_lookup(cands,id);
        char key[33],a[33],b[33];
        lp_id_hex(id,key);
        lp_id_hex(dc ? &dc->ordered[0] : &(lp_id){{0}},a);
        lp_id_hex(dc ? &dc->ordered[1] : &(lp_id){{0}},b);
        fprintf(receipt_out,"{\"event\":\"dag_watch\",\"id\":\"%s\",\"ordered\":[\"%s\",\"%s\"],"
                "\"hits\":%d,\"weights\":[",key,a,b,dc ? dc->hits : 0);
        for (int k=0;k<n_other;k++) {
            const double *weight=lp_idmap_lookup(rel_nbrs[k],id);
            fprintf(receipt_out,"%s%.9g",k ? "," : "",weight ? *weight : 0.0);
        }
        fputs("]}\n",receipt_out);
    }
    if (nc > 0 && require_probes(st, 1)) {
        DagCand *all = lp_alloc(nc * sizeof *all);
        size_t nkeep = 0;
        for (size_t i = 0; i < nc; i++) {
            const DagCand *dc = lp_idmap_at(cands, i);
            /* Require two different testified intervals after ordered recheck. */
            if (lp_id_eq(&dc->ordered[1], &(lp_id){{0}})) continue;
            /* Conditional compound-name filter: reject surnames/halves fused right next to pivot
             * (e.g. "Sherlock Holmes", "Napoleon Bonaparte") by P(adjacent | co-occurs with pivot). */
            const uint32_t *ac = lp_idmap_lookup(adj_counts, &dc->id);
            const uint32_t *cc = lp_idmap_lookup(co_counts, &dc->id);
            if (ac && *ac >= 2 && cc && *cc > 0 && ((double)(*ac) / (double)(*cc)) >= 0.40) continue;
            if (ac && n_piv_rows >= 4 && ((double)(*ac) / (double)n_piv_rows) >= 0.15) continue;
            all[nkeep++] = *dc;
        }
        if (nkeep > 0) {
            lp_id *cids = lp_alloc(nkeep * sizeof *cids);
            for (size_t i = 0; i < nkeep; i++) cids[i] = all[i].id;
            lp_mask *cmasks = lp_zalloc(nkeep * sizeof *cmasks);
            LpPostingStats *cstats = lp_zalloc(nkeep * sizeof *cstats);
            posting_stats_of(st->pg, cids, (int)nkeep, cmasks, NULL, cstats);
            st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nkeep;

            /* Since the pivot is strictly a verified PROPN individual, require narrative
             * co-occurrence answers to also be verified named individuals (PROPN, excluding
             * common nouns like "planets" and Abbr=Yes honorifics like "Dr"). */
            uint8_t *is_true_propn = lp_zalloc(nkeep);
            verify_propn_standings(st, hw, cids, cmasks, nkeep, is_true_propn);

            double max_bits = st->substrate_total > 1 ? log2((double)st->substrate_total + 1.0) : 28.0;
            double total_n = (double)(st->substrate_total > 1 ? st->substrate_total : 300000000LL);

            RankedDagCand *ranked = lp_alloc(nkeep * sizeof *ranked);
            size_t nranked = 0;
            for (size_t i = 0; i < nkeep; i++) {
                if (cstats[i].df <= 0) continue;
                if (hw && lp_highway_contains(hw, &cids[i])) continue;
                if (!is_true_propn[i]) continue;

                double ib = -log2(((double)cstats[i].df + 1.0) / (total_n + 1.0));
                double ifrac = max_bits > 0.0 ? lp_clamp01(ib / max_bits) : 0.5;
                /* Require high entity specificity (excludes generic words/titles like "Dr", "man", "time"). */
                if (ifrac < 0.50) continue;

                /* Mutual information (PMI / lift) between pivot and candidate across pivot's
                 * narrative sentences: true narrative partners (Watson <-> Holmes) concentrate
                 * strongly around pivot, whereas cross-corpus titles (Dr, Miss, Mr) diffuse. */
                const uint32_t *cc_i = lp_idmap_lookup(co_counts, &cids[i]);
                double co_i = (cc_i && *cc_i > 0) ? (double)(*cc_i) : (double)all[i].hits;
                double p_given = (co_i + 0.5) / ((double)n_piv_rows + 1.0);
                double p_base  = ((double)cstats[i].df + 1.0) / (total_n + 1.0);
                double pmi = log2(p_given / p_base);
                if (!(pmi > 4.0)) continue;
                double pmi_sig = max_bits > 0.0 ? lp_clamp01(pmi / (0.50 * max_bits)) : 0.5;

                double fsc = lp_cond_series(lp_cond_series(all[i].score, ifrac), pmi_sig);
                if (!(fsc > 0.0)) continue;
                ranked[nranked++] = (RankedDagCand){
                    .id = all[i].id, .hits = all[i].hits, .final_score = fsc,
                    .best_container = all[i].ordered[0], .corroboration = all[i].ordered[1]
                };
            }
            lp_free(is_true_propn);
            lp_free(cstats); lp_free(cmasks); lp_free(cids);

            if (nranked > 0) {
                lp_sort(ranked, nranked, sizeof *ranked, cmp_ranked_dag_cand);
                top_id = ranked[0].id;
                top_hits = ranked[0].hits;
                top_score = ranked[0].final_score;
                int take_att = firmware_take_count(fw, FW_TAKE_ATTESTATIONS, 4);
                size_t max_emit = take_att > 0 ? (size_t)take_att : 0u;
                size_t emit_n = nranked < max_emit ? nranked : max_emit;
                for (size_t i = 0; i < emit_n; i++) {
                    if (ranked[i].final_score < 0.12) break;
                    if (i > 0 && ranked[i].final_score < 0.80 * top_score) break;
                    Cell *x = cell(fd, &ranked[i].id);
                    if (!retain_tuple_support(st, x, ranked[i].best_container, 1, ranked[i].final_score, anc_mask))
                        continue;
                    x->layer = 0;
                    x->lateral_hop = 0;
                    x->onward = ROUTE_OPEN;
                    x->routes[R_CONTAIN]++;
                    x->traj_votes = ranked[i].hits;
                    x->trajectory[0] = ranked[i].best_container;
                    x->trajectory[1] = ranked[i].corroboration;
                    x->trajectory_support = anc_mask;
                    x->force = lp_cond_parallel(x->force, ranked[i].final_score);
                    bit_union(st->pool, &x->support, &anc_mask);
                    bit_union(st->pool, &x->direct_support, &anc_mask);
                    if (ranked[i].final_score > x->chain_conf) x->chain_conf = ranked[i].final_score;
                    if (!x->has_r) {
                        x->via = pivot.id;
                    }
                    added++;
                }
            }
            lp_free(ranked);
        }
        lp_free(all);
    }

    if (receipt_out) {
        char phex[33], thex[33];
        lp_id_hex(&pivot.id, phex);
        lp_id_hex(&top_id, thex);
        fprintf(receipt_out,
                "{\"event\":\"dag_context\",\"pivot\":\"%s\",\"pivot_begin\":%d,\"pivot_end\":%d,\"t2_rows\":%d,\"above_parents\":%zu,"
                "\"siblings\":%zu,\"rel_nbr\":%zu,\"added\":%d,\"top\":\"%s\",\"top_hits\":%d,\"top_score\":%.4f}\n",
                phex, pivot.begin, pivot.end, n_piv_rows, n_above_parents, n_sibs, n_rel_nbr_total, added, thex, top_hits, top_score);
    }

    if (piv_extra) holds_free(piv_extra, n_piv_extra);
    lp_idmap_free(cands);
    for (int a = 0; a < n_other; a++) lp_idmap_free(rel_nbrs[a]);
    lp_vec_free(&wbuf);
    lp_free(piv_row_idx);
    lp_idmap_free(word_atom_cache);
    lp_idmap_free(co_counts);
    lp_idmap_free(adj_counts);
    lp_idmap_free(piv_t2_set);
    return added;
}

int lp_program_couple_dag_context(State *st, Field *fd, lp_idmap *probed, const int *hub,
                                  const Hold *rows, int nrows, const LpForwardRequest *req){
    (void)hub;
    if (!st || !st->pg || !st->rd || !st->fw || !fd || !probed || !rows || nrows<=0 ||
        st->witness_scoped || envelope_hit(st)) return 0;
    const lp_highway *hw=lp_highway_map(NULL);
    double mean=lp_mean_composed_role(st);
    Bits mask={0};
    int count=0,first=-1;
    for (int i=0;i<st->nocc;i++) {
        if (st->polarity[i]<0) return 0;
        if (!st->composed[i] || !bit_test(&st->open,i) || st->oov_occ[i] ||
            !lp_is_anchor_occ(st,i,mean)) continue;
        if (first<0) first=i;
        if (st->sentence[i]!=st->sentence[first]) return 0;
        bit_set(st->pool,&mask,i);
        count++;
    }
    if (count<2 || lp_program_anchors_coordinated(st,hw)) return 0;
    int *ancs=lp_alloc((size_t)count*sizeof *ancs);
    lp_id *ids=lp_alloc((size_t)count*sizeof *ids);
    lp_mask *masks=lp_zalloc((size_t)count*sizeof *masks);
    uint8_t *named=lp_zalloc((size_t)count);
    lp_idmap **neighbors=lp_zalloc((size_t)count*sizeof *neighbors);
    int at=0;
    for (int i=first;i<st->nocc;i++) if (bit_test(&mask,i)) {
        ancs[at]=i;
        ids[at]=st->occ[i];
        if (st->has_occ_mask[i]) masks[at]=st->occ_mask[i];
        at++;
    }
    verify_propn_standings(st,hw,ids,masks,(size_t)count,named);
    int added=couple_operands(st,fd,probed,rows,nrows,req,ancs,count,mask,named,neighbors);
    lp_free(neighbors); lp_free(named); lp_free(masks); lp_free(ids); lp_free(ancs);
    return added;
}
