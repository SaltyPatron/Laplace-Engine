/* Firmware role evidence and chain traversal. */
#include "query.h"
#include "laplace/highway.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <string.h>

/* ---- what the forward pass reads through the firmware, one way for every command */
/* How hard each word of a sequence pulls, by what it is where it stands (Forward 20.3 ORIENT: "Content obligations come
 * from an occurrence's own evidence"). A word's reading under the firmware's role kind is what the observations of the
 * sequence's run say at the word's place: the observations that hold the word and the word after it in the sequence
 * (their complete junction, read by intersection however common either word is), and, in each record that holds such an observation, a sibling layer of the same length at the same
 * place: a treebank lays its parts of speech along its words that way. A value of the role kind's bank there is one
 * reading; the reading most of them give is the word's, and the firmware's weight for it is how hard the word pulls.
 * What a word is said to be with no place (an exception list's noun, a tag claimed of the word) takes no part.
 * out[i] is -1 where no observation of the run gives one reading, or the firmware names no weight for it: the word
 * stays an obligation, at the weight its caller gives a word nothing says. reading/votes/seen (each may be NULL): the
 * reading taken, the observations that give it, and the observations that give any. Three round trips a sequence. */
typedef struct { size_t obs; int pos, occ; } RoleSpot;
typedef struct { size_t obs, sib; } RoleLink;
typedef struct { lp_id v; int n; } RoleTally;
static int spot_order(const void *a, const void *b){
    const RoleSpot *x = a, *y = b;
    if (x->occ != y->occ) return x->occ < y->occ ? -1 : 1;
    if (x->obs != y->obs) return x->obs < y->obs ? -1 : 1;
    return x->pos < y->pos ? -1 : x->pos > y->pos;
}
static int link_order(const void *a, const void *b){ const RoleLink *x = a, *y = b; return x->obs < y->obs ? -1 : x->obs > y->obs; }
static int is_word(const lp_id *id, const lp_layout *fl, const lp_field *alpha, const lp_field *gc, int32_t nd){
    int64_t cp = lp_tier0_codepoint(T0, id); if (cp < 0) return 1;            /* a composition is a word; a letter or digit is one */
    return (alpha && lp_flags_get(fl, (uint32_t)cp, alpha)) || (gc && nd >= 0 && lp_flags_get(fl, (uint32_t)cp, gc) == (uint32_t)nd);
}
const lp_bank *lp_role_bank(const lp_highway *hw, const Firmware *fw){
    if (!hw || !fw || !fw->role_by[0]) return NULL;
    char bn[96]; size_t bi = 0;
    for (; fw->role_by[bi] && bi + 1 < sizeof bn; bi++) {
        unsigned char ch = (unsigned char)fw->role_by[bi];
        bn[bi] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 'a' - 'A') : (char)ch;
    }
    bn[bi] = 0;
    return lp_highway_bank(hw, bn);
}

/* Resolve a unique structural hint, without assigning a claim or vote. */
int lp_mask_role(const lp_highway *hw,const lp_bank *bank,const Firmware *fw,lp_mask mask){
    if (!bank || !bank->flags || !bank->list || !hw) return -1;
    lp_mask field=mask&lp_mask_field(bank);
    if (!field || (field&(field-1))) return -1;
    for (int z=0;z<fw->nrole;z++) {
        int64_t slot=lp_highway_slot(hw,bank->list,&fw->id.role[z]);
        if (slot>=0 && lp_mask_has(mask,bank,(uint32_t)slot)) return z;
    }
    return -1;
}

void roles_of(PGconn *pg, Firmware *fw, const lp_id *seq, const uint8_t *word, const lp_mask *masks, int n, double *out, lp_id *reading, int *votes, int *seen, uint64_t *trips){
    for (int i = 0; i < n; i++) { out[i] = -1.0; if (reading) memset(&reading[i], 0, sizeof(lp_id)); if (votes) votes[i] = 0; if (seen) seen[i] = 0; }
    if (!n || !fw->role_by[0]) return;
    firmware_ids(fw);
    const lp_highway *highway=lp_highway_map(NULL);
    const lp_bank *bank=lp_role_bank(highway,fw);
    if (!bank || !bank->list || !bank->list->count) return;
    /* A mask-only weight request has no testimonial output. If any token
     * needs context, preserve the full ordered run for junction matching. */
    if (masks && !reading && !votes && !seen) {
        bool complete=true;
        for (int i=0;i<n;i++) if (word[i]) {
            int z=lp_mask_role(highway,bank,fw,masks[i]);
            if (z<0) { complete=false; break; }
            out[i]=fw->role[z];
        }
        if (complete) return;
        for (int i=0;i<n;i++) out[i]=-1.0;
    }
    const lp_layout *fl = lp_flags_map(NULL); const lp_field *alpha = fl ? lp_flags_field(fl, "Alphabetic") : NULL, *gc = fl ? lp_flags_field(fl, "General_Category") : NULL;
    int32_t nd = gc ? lp_flags_value(fl, gc, "Nd") : -1;
    int *at = malloc(sizeof(int) * (size_t)n), nw = 0; for (int i = 0; i < n; i++) if (word[i]) at[nw++] = i;
    if (!nw) { free(at); return; }
    /* the junctions: each word with the word after it; a word alone is its own */
    int np = nw > 1 ? nw - 1 : 1; lp_id *left = malloc(sizeof(lp_id) * (size_t)np), *right = malloc(sizeof(lp_id) * (size_t)np);
    for (int k = 0; k < np; k++) { left[k] = seq[at[k]]; right[k] = seq[at[nw > 1 ? k + 1 : 0]]; }
    Args q = { 0 }; arg_ids(&q, left, (size_t)np); arg_ids(&q, right, (size_t)np); arg_null(&q); /* Every matching observation votes. */
    PGresult *r1 = db_call(pg, LP_SQL_ROLE_JUNCTIONS, &q);
    if (trips) (*trips)++;
    lp_idmap *obs = lp_idmap_new(); lp_vec(Run) runs = { 0 }; lp_vec(RoleSpot) spots = { 0 };
    for (int row = 0; row < PQntuples(r1); row++) {
        int k = (int)col_i64(r1, row, 0) - 1; if (k < 0 || k >= np) continue;
        bool fresh; size_t oi = lp_idmap_put(obs, col_id(r1, row, 1), &fresh);
        if (fresh) lp_push(&runs, run_of((const uint8_t *)PQgetvalue(r1, row, 2), (size_t)PQgetlength(r1, row, 2)));
        const Run *rn = &runs.v[oi];
        for (int p = 0; p < rn->n; p++) {
            if (!lp_id_eq(&rn->id[p], &left[k])) continue;
            if (nw == 1) { lp_push(&spots, (RoleSpot){ oi, p, at[0] }); continue; }
            int nx = p + 1; while (nx < rn->n && !is_word(&rn->id[nx], fl, alpha, gc, nd)) nx++;   /* the next word, past a space or a mark */
            if (nx < rn->n && lp_id_eq(&rn->id[nx], &right[k])) { lp_push(&spots, (RoleSpot){ oi, p, at[k] }); lp_push(&spots, (RoleSpot){ oi, nx, at[k + 1] }); }
        }
    }
    PQclear(r1); args_free(&q);
    /* the records that hold those observations (a record says claims of its own, so either kind), and the other layers they hold */
    lp_vec(RoleLink) links = { 0 }; lp_idmap *sib = lp_idmap_new(); size_t nobs = lp_idmap_count(obs);
    if (spots.n) {
        for (size_t begin = 0; begin < nobs; ) {
            size_t amount = nobs - begin; if (amount > DB_ID_WINDOW) amount = DB_ID_WINDOW;
            Args q2 = { 0 }; arg_ids(&q2, lp_idmap_keys(obs) + begin, amount); arg_i64(&q2, -1); /* Complete record membership before sibling matching. */
            PGresult *r2 = db_call(pg, LP_SQL_ROLE_HOLDERS, &q2);
            if (trips) (*trips)++;
            for (int row = 0; row < PQntuples(r2); row++) {
                size_t oi = begin + (size_t)col_i64(r2, row, 0) - 1; if (oi >= nobs) continue;
                Run rec = run_of((const uint8_t *)PQgetvalue(r2, row, 1), (size_t)PQgetlength(r2, row, 1)); lp_idmap *once = lp_idmap_new();
                for (int c = 0; c < rec.n; c++) {
                    if (lp_id_eq(&rec.id[c], lp_idmap_key(obs, oi))) continue;
                    bool fresh; lp_idmap_put(once, &rec.id[c], &fresh); if (!fresh) continue;
                    lp_push(&links, (RoleLink){ oi, lp_idmap_put(sib, &rec.id[c], &fresh) });
                }
                lp_idmap_free(once); free(rec.id);
            }
            PQclear(r2); args_free(&q2); begin += amount;
        }
    }
    size_t nsib=lp_idmap_count(sib);
    if (nsib>INT_MAX) { fprintf(stderr,"role siblings exceed paths_of count width\n"); exit(1); }
    Run *sruns=calloc(nsib?nsib:1,sizeof(Run));
    if (nsib) {
        int nh = 0; Hold *h = paths_of(pg, lp_idmap_keys(sib), (int)nsib, &nh); if (trips) (*trips)++;
        for (int i = 0; i < nh; i++) if (h[i].src >= 0 && (size_t)h[i].src < nsib && !sruns[h[i].src].id) sruns[h[i].src] = run_of(h[i].path, (size_t)h[i].path_len);
        holds_free(h, nh);
    }
    /* each observation of the run, at the word's place, in each layer laid along it: one reading */
    if (spots.n > 1) lp_sort(spots.v, spots.n, sizeof(RoleSpot), spot_order);
    if (links.n > 1) lp_sort(links.v, links.n, sizeof(RoleLink), link_order);
    /* Only members of this exact bank list can enter the tally. Each
     * distinct ID consumes at most one slot, regardless of vote count. */
    RoleTally *tally=lp_alloc(sizeof *tally*(size_t)bank->list->count);
    int nt=0,occ=-1;
    for (size_t s = 0; s <= spots.n; s++) {
        if (s == spots.n || spots.v[s].occ != occ) {                          /* a word's readings are all in: take the one most give */
            if (occ >= 0 && nt) { int best = 0, tied = 0, all = 0;
                for (int t=0;t<nt;t++) {
                    if (tally[t].n>INT_MAX-all) { fprintf(stderr,"role vote sum exceeds int\n"); exit(1); }
                    all+=tally[t].n;
                    if (tally[t].n>tally[best].n) { best=t; tied=0; }
                    else if (t!=best && tally[t].n==tally[best].n) tied=1;
                }
                if (seen) seen[occ] = all;
                if (!tied) { if (reading) reading[occ] = tally[best].v; if (votes) votes[occ] = tally[best].n;
                    for (int z = 0; z < fw->nrole; z++) if (lp_id_eq(&tally[best].v, &fw->id.role[z])) { out[occ] = fw->role[z]; break; } } }
            if (s == spots.n) break;
            occ = spots.v[s].occ; nt = 0;
        }
        if (s > 0 && !spot_order(&spots.v[s], &spots.v[s - 1])) continue;    /* one place of one observation, reached from both its junctions */
        const RoleSpot *sp = &spots.v[s]; const Run *o = &runs.v[sp->obs];
        size_t lo = 0, hi = links.n; while (lo < hi) { size_t mid = (lo + hi) / 2; if (links.v[mid].obs < sp->obs) lo = mid + 1; else hi = mid; }
        for (size_t l = lo; l < links.n && links.v[l].obs == sp->obs; l++) {
            const Run *layer = &sruns[links.v[l].sib]; if (!layer->id || layer->n != o->n) continue;
            const lp_id *v = &layer->id[sp->pos]; if (lp_highway_slot(highway, bank->list, v) < 0) continue;
            int t = 0; while (t < nt && !lp_id_eq(&tally[t].v, v)) t++;
            if (t==nt) tally[nt++]=(RoleTally){*v,0};
            if (tally[t].n==INT_MAX) { fprintf(stderr,"role vote count exceeds int\n"); exit(1); }
            tally[t].n++;
        }
    }
    lp_free(tally);
    for (size_t i = 0; i < runs.n; i++) free(runs.v[i].id); lp_vec_free(&runs);
    for (size_t i = 0; i < nsib; i++) free(sruns[i].id); free(sruns);
    lp_vec_free(&spots); lp_vec_free(&links); lp_idmap_free(obs); lp_idmap_free(sib); free(left); free(right); free(at);
}
/* The strands of a set a firmware takes: the top n, or, when the firmware says how near a tie has to be, any strand
 * that near the one above it may be taken in its place. */
void take_top(Claim *cl, int n, int want, const Firmware *fw, unsigned *seed){
    if (fw->top_within <= 0 || !seed) return;
    for (int i = 0; i < n && i < want; i++) { int tied = i; while (tied + 1 < n && cl[i].conf - cl[tied + 1].conf <= fw->top_within) tied++;
        if (tied > i) { int pick = i + (int)(rand_r(seed) % (unsigned)(tied - i + 1)); Claim t = cl[i]; cl[i] = cl[pick]; cl[pick] = t; } }
}
/* A chain the firmware names, followed from a word: each relation in turn, the strands that hold where the chain stands
 * (or, past the first step, one of the things it is made of, the last first, the word itself last) in their witness's
 * order, then by standing. At the first step the strand to the oriented reading is taken where the chain passes
 * through it; otherwise the top, as the firmware takes it (seed NULL: the top every time). The first of the firmware's
 * chains that reaches its end answers. Returns the steps the answering chain took, or, when none reached its end, the
 * most the last one tried took and -1 in *alt; *last is the last strand taken. */
int chain_follow(PGconn *pg, Reader *rd, Firmware *fw, const lp_id *word, const lp_id *reading, unsigned *seed, ChainFork fork, void *fork_ctx, lp_id *answer, ClaimStanding *last, int *alt){
    firmware_ids(fw); int steps = 0;
    const lp_highway *hw = lp_highway_map(NULL);
    const lp_list *lang_list = hw ? lp_highway_list(hw, "language") : NULL;
    for (*alt = 0; *alt < fw->nalt; (*alt)++) {
        lp_id cur = *word; steps = 0;
        for (int z = 0; z < fw->nchain[*alt]; z++) {
            int n = 0, *source = NULL;
            Claim *cl = claims_each(pg, &cur, 1, &fw->id.chain[*alt][z], CLAIM_FIRST, fw->fan, fw->k, &n, &source);
            if (!n && z > 0 && lp_tier0_codepoint(T0, &cur) < 0) {
                free(source); free(cl); cl = NULL; source = NULL;
                Ids candidates = { 0 };
                size_t count = reader_parts(rd, &cur, NULL, 0);
                Ids parts = { 0 };
                lp_vec_reserve(&parts, count);
                reader_parts(rd, &cur, parts.v, count);
                for (size_t i = count; i-- > 0; ) {
                    if (lp_tier0_codepoint(T0, &parts.v[i]) >= 0 || lp_id_eq(&parts.v[i], word)) continue;
                    if (hw && lp_highway_bank_of(hw, &parts.v[i], NULL)) continue;
                    if (lang_list && lp_highway_slot(hw, lang_list, &parts.v[i]) >= 0) continue;
                    lp_push(&candidates, parts.v[i]);
                }
                lp_vec_free(&parts);
                lp_push(&candidates, *word);
                if (candidates.n > INT_MAX) { fputs("chain candidates exceed the reader's addressable range\n", stderr); exit(1); }
                cl = claims_each(pg, candidates.v, (int)candidates.n, &fw->id.chain[*alt][z], CLAIM_FIRST, fw->fan, fw->k, &n, &source);
                lp_vec_free(&candidates);
            }
            /* The source order remains the firmware's priority. Read all
             * candidates together, then retain the first supported subject. */
            if (n) { int first = source[0], keep = 0; while (keep < n && source[keep] == first) keep++; n = keep; }
            free(source);
            if (!n) { free(cl); break; }
            if (n > 1) {
                positions_of(pg, cl, n);
                if (fw->order_witness) lp_sort(cl, (size_t)n, sizeof(Claim), claim_by_position);
            }
            int take = -1;
            if (z == 0 && reading) for (int k = 0; k < n; k++) if (lp_id_eq(&cl[k].part[cl[k].np - 1], reading)) { take = k; break; }
            if (take < 0 && fork && n > 1) take = fork(fork_ctx, cl, n);        /* what the context supports, when it tells the branches apart */
            if (take < 0) { take_top(cl, n, 1, fw, seed); take = 0; }
            *last = (ClaimStanding){ cl[take].r, cl[take].matches, cl[take].id }; cur = cl[take].part[cl[take].np - 1]; steps++; free(cl);
        }
        if (steps == fw->nchain[*alt]) { *answer = cur; return steps; }
    }
    *alt = -1; return steps;
}
