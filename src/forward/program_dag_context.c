/* Ordered narrative intersection over initial observations, lexical
 * neighborhoods and their testified ancestors. Curated predicate scopes
 * and signed obligations require explicit claims. */
#include "program_internal.h"
#include "program_endpoints.h"
#include <math.h>
#include <omp.h>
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

/* Use the same containment edges as the database's witness proof. A
 * registry field or lineage link is never an adjacent utterance. */
static bool content_vertex(lp_path path,size_t k){
    uint32_t said=lp_path_said(path,k);
    return said!=LP_SAID_METADATA && said!=LP_SAID_DEPENDENCE;
}

static bool pivot_child(lp_path path,size_t k,const lp_idmap *pivots){
    lp_id id=lp_path_id(path,k);
    return content_vertex(path,k) && lp_idmap_find(pivots,&id)>=0;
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

typedef struct { Bits mask; double weight; } Trigger;
typedef struct { lp_id id; DagVote vote; } ScoredVote;
typedef lp_vec(ScoredVote) ScoredVotes;

/* Score non-prompt content words within a bounded content-word gap of ALL secondary anchors'
 * CILI neighborhoods inside one narrative sentence path. Every secondary anchor `k = 0..n_other-1`
 * must match in this sentence (prevents 1-of-2 anchor leaks on 3-anchor prompts). */
static void score_segment(const State *st, const lp_id *container_id,
                          int sent_dist, const DagPivot *pivot, lp_idmap *triggers,
                          int n_other, OccPool *pool, ScoredVotes *votes, const Ids *wbuf){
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
    for (int a=0;a<n_other;a++) bit_set(pool,&all_mask,a);
    const Firmware *fw = st->fw;
    double hop_keep = lp_clamp01(1.0 - fw->lambda);
    double tree_decay = pow(hop_keep, (double)sent_dist + (sent_dist > 0 ? 1.0 : 0.0));
    if (fw->window <= 0) return;
    size_t window = (size_t)fw->window;
    Trigger *trig = lp_zalloc(wbuf->n * sizeof *trig);
    Bits seen={0};
    for (size_t t = 0; t < wbuf->n; t++) {
        const Trigger *match=lp_idmap_lookup(triggers,wbuf->v+t);
        if (!match) continue;
        trig[t]=*match;
        bit_union(pool,&seen,&trig[t].mask);
    }
    if (!bit_equal(&seen,&all_mask)) { lp_free(trig); return; }

    for (size_t j = 0; j < wbuf->n; j++) {
        const lp_id *vid = &wbuf->v[j];
        if (lp_id_eq(vid,&pivot->id) || lp_id_eq(vid, &st->prompt) || lp_id_eq(vid, &st->handle)) continue;
        if (lp_idmap_find(st->occurrence_keys, vid) >= 0) continue;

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
                /* A name can also have a relational reading. Require a
                 * distinct lexical witness in this interval, even when
                 * the proposed name occurs again on the same path. */
                if (!bit_any(&trig[t].mask) || lp_id_eq(vid,wbuf->v+t)) continue;
                size_t gap = t < j ? j - t : t - j;
                if (!sent_dist) {
                    size_t to_pivot = direction ? last - t : t - first;
                    if (to_pivot < gap) gap = to_pivot;
                }
                if (gap > window) continue;
                bit_union(pool,&covered,&trig[t].mask);
                double w = trig[t].weight * tree_decay / (1.0 + 0.5 * (double)gap);
                if (w > strength) { strength=w; strongest=t; }
            }
            if (bit_equal(&covered,&all_mask) && strength > vote_w) { vote_w=strength; best=strongest; }
        }
        if (!(vote_w > 0.0)) continue;
        lp_push(votes,((ScoredVote){*vid,{*container_id,wbuf->v[best],vote_w,sent_dist}}));
    }
    lp_free(trig);
}

/* A tier is structural altitude. A single path can contain multiple
 * utterances. Never join a question to whatever happens to follow it. */
static void score_sentence_window(const State *st, lp_path path, const lp_id *container_id,
                                  int sent_dist, const DagPivot *pivot,
                                  lp_idmap *triggers, int n_other,
                                  OccPool *pool, ScoredVotes *votes, Ids *wbuf, lp_idmap *word_atom_cache){
    if (path.n < 3 || n_other <= 0) return;
    wbuf->n = 0;
    for (size_t k = 0; k < path.n; k++) {
        lp_id vid = lp_path_id(path, k);
        if (!sent_dist && ends_pivot(st,pivot,path,k,&vid)) { lp_push(wbuf,pivot->id); continue; }
        int32_t cp = lp_tier0_codepoint(T0, &vid);
        if (cp >= 0 && u_hasBinaryProperty(cp, UCHAR_S_TERM)) {
            score_segment(st, container_id, sent_dist, pivot, triggers, n_other, pool, votes, wbuf);
            wbuf->n = 0;
            continue;
        }
        const uint32_t *is_w=lp_idmap_lookup(word_atom_cache,&vid);
        if (is_w && *is_w) lp_push(wbuf,vid);
    }
    score_segment(st, container_id, sent_dist, pivot, triggers, n_other, pool, votes, wbuf);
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
    size_t trips=np ? 1+(np-1)/DB_ID_WINDOW : 0;
    if (np>INT_MAX) st->path_error=1;
    if (!np || np>INT_MAX || !require_probes(st,trips)) {
        lp_free(p_tag); lp_free(p_cand); lp_free(pairs);
        return;
    }

    lp_rating *rats = lp_zalloc(np * sizeof *rats);
    uint8_t *rhas = lp_zalloc(np);
    standings_ids_of(st->pg, pairs, (int)np, rats, NULL, rhas);
    st->trips+=trips; st->work.db_probes+=trips;
    for (size_t i=0;i<np;i++) st->work.rows_scanned+=rhas[i]!=0;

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
    for (int k = 0; k < n_anc; k++) {
        if (!anc_is_propn[k]) continue;
        int o = ancs[k];
        int64_t d = st->df_exact[o] > 0 ? st->df_exact[o] : st->df[o];
        if (d <= 0) continue;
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

    /* A wire batch width is independent of the number of paths containing
     * a pivot. Fetch the complete observation set if the initial fan omitted it. */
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
        piv_extra=holds_trajectory_union(st->pg,&st->occ[piv_occ],1,st->witness_scope,
                                         st->nwitness_scope,st->witness_scoped,&n_piv_extra);
        st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)n_piv_extra;
        if (piv_extra && n_piv_extra > 0) {
            piv_src_rows = piv_extra;
            piv_src_nrows = n_piv_extra;
            piv_match_src = -1; /* union rows have no per-key ordinal */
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
    lp_idmap *last_path=lp_idmap_new();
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
            uint32_t *last=lp_idmap_get(last_path,&wbuf.v[j],NULL);
            if (*last!=(uint32_t)kept_pivots) {
                *last=(uint32_t)kept_pivots;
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

    lp_idmap_free(last_path);
    n_piv_rows=kept_pivots;
    if (n_piv_rows == 0) {
        if (piv_extra) holds_free(piv_extra, n_piv_extra);
        lp_vec_free(&wbuf); lp_free(piv_row_idx);
        lp_idmap_free(word_atom_cache); lp_idmap_free(co_counts);
        lp_idmap_free(adj_counts); lp_idmap_free(piv_t2_set);
        return 0;
    }

    /* Collect all eligible sibling paths before projecting lexical forms.
     * Keep their bytes owned by the result through the scoring pass. */
    typedef struct { lp_path path; lp_id parent; int distance; } Sibling;
    lp_vec(Sibling) siblings={0};
    PGresult *q_sib=NULL;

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
        /* Stage C: Batch-unpack parent paths, discarding claim/tuple wrappers,
         * and collect bounded sibling sentences (ordinal ± window). */
        lp_idmap *sib_map = lp_idmap_sized(sizeof(SibInfo));
        if (lp_idmap_count(par_ids) && require_probes(st, 1)) {
            Args pa = {0};
            arg_ids(&pa, lp_idmap_keys(par_ids), lp_idmap_count(par_ids));
            PGresult *q_par = call_st(st, LP_SQL_PHYSICALITIES, &pa);
            args_free(&pa);
            int win = fw->window;

            /* Climbing more than one level also returns ancestors with
             * no pivot interval of their own. Prove only actual parent
             * candidates. No sibling can vote before that proof. */
            lp_idmap_clear(par_ids);
            lp_vec(int) candidates={0};
            for (int r = 0; r < PQntuples(q_par); r++) {
                if (PQgetisnull(q_par, r, 1) || PQgetisnull(q_par, r, 2)) continue;
                uint64_t pmask = col_mask256(q_par, r, 2).w[0];
                if (pmask & ((UINT64_C(1) << LP_KIND_CLAIM) | (UINT64_C(1) << LP_KIND_TUPLE))) continue;
                const uint8_t *raw = (const uint8_t *)PQgetvalue(q_par, r, 1);
                size_t raw_len = (size_t)PQgetlength(q_par, r, 1);
                if (lp_is_internal_metadata_path(st->c, raw, raw_len)) continue;
                lp_id par_ent = *col_id(q_par, r, 0);
                lp_path pp = lp_path_of(raw, raw_len);
                if (pp.n < 2) continue;
                for (size_t k=0;k<pp.n;k++) if (pivot_child(pp,k,piv_t2_set)) {
                    lp_idmap_put(par_ids,&par_ent,NULL);
                    lp_push(&candidates,r);
                    break;
                }
            }
            lp_program_testimony_paths(st,par_ids);
            n_above_parents=lp_idmap_count(par_ids);
            for (size_t i=0;i<candidates.n;i++) {
                int r=candidates.v[i];
                lp_id par_ent=*col_id(q_par,r,0);
                if (lp_idmap_find(par_ids,&par_ent)<0) continue;
                lp_path pp=lp_path_of((const uint8_t *)PQgetvalue(q_par,r,1),(size_t)PQgetlength(q_par,r,1));
                for (size_t k = 0; k < pp.n; k++) {
                    if (!pivot_child(pp,k,piv_t2_set)) continue;
                    /* Adjacent runs are one step apart. Count every
                     * intervening position without expanding a run. */
                    for (int dir=-1;dir<=1;dir+=2) {
                        size_t j=k;
                        for (int sd=1;sd<=win;) {
                            if (dir<0 ? j==0 : j+1==pp.n) break;
                            j=dir<0?j-1:j+1;
                            if (!content_vertex(pp,j)) break;
                            lp_id sid=lp_path_id(pp,j);
                            if (lp_tier0_codepoint(T0,&sid)<0 && lp_idmap_find(piv_t2_set,&sid)<0) {
                                bool fresh;
                                SibInfo *si=lp_idmap_get(sib_map,&sid,&fresh);
                                if (fresh || sd<si->sent_dist ||
                                    (sd==si->sent_dist && lp_id_cmp(&par_ent,&si->parent)<0)) {
                                    si->parent=par_ent;
                                    si->sent_dist=sd;
                                }
                            }
                            uint32_t run=lp_path_run(pp,j);
                            if (run>(uint32_t)(win-sd)) break;
                            sd+=(int)run;
                        }
                    }
                }
            }
            lp_vec_free(&candidates);
            PQclear(q_par);
        }
        lp_idmap_free(par_ids);

        /* Stage D: Batch-unpack bounded sibling sentences and score relational concordance. */
        n_sibs = lp_idmap_count(sib_map);
        if (n_sibs > 0 && require_probes(st, 1)) {
            Args sa = {0};
            arg_ids(&sa, lp_idmap_keys(sib_map), n_sibs);
            q_sib = call_st(st, LP_SQL_PHYSICALITIES, &sa);
            args_free(&sa);
            for (int r = 0; r < PQntuples(q_sib); r++) {
                if (PQgetisnull(q_sib, r, 1) || PQgetisnull(q_sib, r, 2)) continue;
                uint64_t smask = col_mask256(q_sib, r, 2).w[0];
                if (smask & ((UINT64_C(1) << LP_KIND_CLAIM) | (UINT64_C(1) << LP_KIND_TUPLE))) continue;
                lp_id sib_ent = *col_id(q_sib, r, 0);
                const SibInfo *si = lp_idmap_lookup(sib_map, &sib_ent);
                if (!si) continue;
                const uint8_t *raw = (const uint8_t *)PQgetvalue(q_sib, r, 1);
                size_t raw_len = (size_t)PQgetlength(q_sib, r, 1);
                if (lp_is_internal_metadata_path(st->c, raw, raw_len)) continue;
                lp_path sp = lp_path_of(raw, raw_len);
                if (sp.n<3) continue;
                lp_push(&siblings,((Sibling){sp,si->parent,si->sent_dist}));
                for (size_t k=0;k<sp.n;k++) {
                    lp_id id=lp_path_id(sp,k);
                    bool fresh;
                    uint32_t *word=lp_idmap_get(word_atom_cache,&id,&fresh);
                    if (fresh) *word=lp_is_uax29_word_atom_id(&id);
                }
            }
        }
        lp_idmap_free(sib_map);
    }

    /* All possible trigger words are now known, including explicit watches.
     * Expansion still requires a match on the pivot's own path. */
    for (int i=0;i<req->nwatch;i++) {
        bool fresh;
        uint32_t *word=lp_idmap_get(word_atom_cache,req->watch_ids+i,&fresh);
        if (fresh) *word=lp_is_uax29_word_atom_id(req->watch_ids+i);
    }
    int n_other=lp_program_relation_words(st,fd,hw,ancs,anc_is_propn,n_anc,pivot.begin,pivot.end,
                                          co_counts,word_atom_cache,rel_nbrs);
    lp_idmap *triggers=lp_idmap_sized(sizeof(Trigger));
    size_t n_rel_nbr_total=0;
    for (int a=0;a<n_other;a++) {
        lp_idmap *m=rel_nbrs[a];
        n_rel_nbr_total+=lp_idmap_count(m);
        for (size_t i=0;i<lp_idmap_count(m);i++) {
            Trigger *t=lp_idmap_get(triggers,lp_idmap_key(m,i),NULL);
            bit_set(st->pool,&t->mask,a);
            double w=*(double *)lp_idmap_at(m,i);
            if (w>t->weight) t->weight=w;
        }
    }
    lp_idmap *cands=lp_idmap_sized(sizeof(DagCand));
    if (n_other && !envelope_hit(st)) {
        /* All path bytes and handle maps are immutable here. Give each lane
         * private occurrence storage, then fold contiguous path ranges in
         * their original order regardless of the team size. */
        size_t paths=(size_t)n_piv_rows+siblings.n;
        int lanes=omp_get_max_threads();
        if ((size_t)lanes>paths) lanes=(int)paths;
        ScoredVotes *votes=lp_zalloc((size_t)lanes*sizeof *votes);
        int workers=0;
        #pragma omp parallel num_threads(lanes) reduction(+:workers)
        {
            int lane=omp_get_thread_num(),team=omp_get_num_threads();
            size_t lo=paths*(size_t)lane/team,hi=paths*(size_t)(lane+1)/team;
            OccPool *pool=occ_pool_new();
            Ids buf={0};
            ScoredVotes local={0};
            workers++;
            for (size_t i=lo;i<hi;i++) {
                if (i<(size_t)n_piv_rows) {
                    const Hold *row=piv_src_rows+piv_row_idx[i];
                    lp_path p=lp_path_of(row->path,(size_t)row->path_len);
                    score_sentence_window(st,p,&row->entity,0,&pivot,triggers,n_other,pool,&local,&buf,word_atom_cache);
                } else {
                    const Sibling *s=siblings.v+(i-n_piv_rows);
                    score_sentence_window(st,s->path,&s->parent,s->distance,&pivot,triggers,n_other,pool,&local,&buf,word_atom_cache);
                }
            }
            votes[lane]=local;
            lp_vec_free(&buf);
            occ_pool_free(pool);
        }
        for (int lane=0;lane<workers;lane++) {
            for (size_t i=0;i<votes[lane].n;i++) {
                const ScoredVote *v=votes[lane].v+i;
                DagCand *dc=lp_idmap_get(cands,&v->id,NULL);
                dc->id=v->id;
                lp_push(&dc->votes,v->vote);
            }
            lp_vec_free(&votes[lane]);
        }
        lp_free(votes);
        if (lp_program_cli_times && st->trace_out)
            fprintf(st->trace_out,"[TIME] dag_score paths=%zu workers=%d requested=%d\n",paths,workers,lanes);
    }
    lp_idmap_free(triggers);
    lp_vec_free(&siblings);
    if (q_sib) PQclear(q_sib);

    /* Stage E: Strict multi-container corroboration, conditional compound-name rejection,
     * self-information filter, and Glicko-2 UPOS verification. */
    size_t nc = lp_idmap_count(cands);
    /* Watched proofs are written to one ordered receipt stream. */
    #pragma omp parallel for schedule(static) if(nc>1 && !req->nwatch)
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
            if (hw && lp_highway_contains(hw,&dc->id)) continue;
            all[nkeep++] = *dc;
        }
        if (nkeep > 0) {
            lp_id *cids = lp_alloc(nkeep * sizeof *cids);
            for (size_t i = 0; i < nkeep; i++) cids[i] = all[i].id;
            lp_mask *cmasks = lp_zalloc(nkeep * sizeof *cmasks);
            lp_program_posting_stats(st,cids,nkeep,cmasks,NULL,NULL);

            /* Since the pivot is strictly a verified PROPN individual, require narrative
             * co-occurrence answers to also be verified named individuals (PROPN, excluding
             * common nouns like "planets" and Abbr=Yes honorifics like "Dr"). */
            uint8_t *is_true_propn = lp_zalloc(nkeep);
            verify_propn_standings(st, hw, cids, cmasks, nkeep, is_true_propn);
            size_t eligible=0;
            for (size_t i=0;i<nkeep;i++) if (is_true_propn[i]) {
                cids[eligible]=cids[i];
                all[eligible++]=all[i];
            }
            if (lp_program_cli_times && st->trace_out)
                fprintf(st->trace_out,"[TIME] dag_candidates paths=%zu masks=%zu counts=%zu\n",nc,nkeep,eligible);
            nkeep=eligible;
            LpPostingStats *cstats=nkeep ? lp_zalloc(nkeep*sizeof *cstats) : NULL;
            lp_program_posting_stats(st,cids,nkeep,NULL,NULL,cstats);

            double max_bits = st->substrate_total > 1 ? log2((double)st->substrate_total + 1.0) : 28.0;
            double total_n = (double)(st->substrate_total > 1 ? st->substrate_total : 300000000LL);

            RankedDagCand *ranked = nkeep ? lp_alloc(nkeep * sizeof *ranked) : NULL;
            size_t nranked = 0;
            for (size_t i = 0; i < nkeep; i++) {
                if (cstats[i].df <= 0) continue;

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
