/* Forward CHAIN fork selection and multi-hop chain_from. */
#include "program_endpoints.h"

typedef struct { State *st; const lp_id *word; int last_hold, last_n; } ForkCtx;
/* Structural arity is independent of the number of candidate branches. */
static size_t fork_parts(Reader *reader,const lp_id *id,Ids *scratch){
    size_t n=reader_parts(reader,id,NULL,0);
    if (!n) return 0;
    lp_vec_reserve(scratch,n);
    return reader_parts(reader,id,scratch->v,n);
}
static int fork_choice(void *vc, const Claim *cl, int n){
    ForkCtx *fc = vc; State *st = fc->st; const Firmware *fw = st->fw;
    lp_id *ends = malloc(sizeof(lp_id) * (size_t)n);
    for (int k = 0; k < n; k++) ends[k] = cl[k].part[cl[k].np - 1];
    lp_idmap **rec = calloc((size_t)n, sizeof *rec);
    for (int k = 0; k < n; k++) { bool f; rec[k] = lp_idmap_new(); lp_idmap_put(rec[k], &ends[k], &f); }
    Ids keys={0}, scratch={0}; lp_vec(int) branch={0};
    reader_prefetch_direct(st->rd,ends,(size_t)n);
    for (int k=0;k<n;k++) { lp_push(&keys,ends[k]); lp_push(&branch,k); }
    for (int k=0;k<n;k++) {
        size_t np=fork_parts(st->rd,&ends[k],&scratch);
        for (size_t v=0;v<np;v++) {
            lp_id child=scratch.v[v];
            if (lp_tier0_codepoint(T0,&child)>=0 || lp_id_eq(&child,fc->word) || table_find(&child)) continue;
            bool fresh; lp_idmap_put(rec[k],&child,&fresh);
            if (fresh) { lp_push(&keys,child); lp_push(&branch,k); }
        }
    }
    Ids rv = { 0 };
    for (size_t at=0;at<keys.n;) {
        size_t len=keys.n-at; if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
        int m1=0;
        Hold *c1=holds_capped_scoped(st->pg,keys.v+at,(int)len,-1,0,1,
            st->witness_scope,st->nwitness_scope,st->witness_scoped,NULL,&m1);
        st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)m1;
        for (int r=0;r<m1;r++) {
            int src=c1[r].src;
            if (src<0 || (size_t)src>=len || !c1[r].claim) continue;
            size_t pos=at+(size_t)src;
            path_into(&rv,lp_path_of(c1[r].path,(size_t)c1[r].path_len));
            int other=lp_tuple_other(rv.v,rv.n,&keys.v[pos]);
            if (other>=0) lp_idmap_put(rec[branch.v[pos]],&rv.v[other],NULL);
        }
        holds_free(c1,m1); at+=len;
    }
    lp_vec_free(&rv);
    /* Each identity is expanded at most once per branch. Prefetch the
     * whole next level, including branches with repeated descendants. */
    size_t *done=calloc((size_t)n,sizeof *done);
    for (;;) {
        keys.n=0;
        for (int k=0;k<n;k++) for (size_t i=done[k];i<lp_idmap_count(rec[k]);i++)
            lp_push(&keys,*lp_idmap_key(rec[k],i));
        if (!keys.n) break;
        reader_prefetch_direct(st->rd,keys.v,keys.n);
        for (int k=0;k<n;k++) {
            size_t end=lp_idmap_count(rec[k]);
            for (size_t i=done[k];i<end;i++) {
                lp_id id=*lp_idmap_key(rec[k],i);
                size_t np=fork_parts(st->rd,&id,&scratch);
                for (size_t v=0;v<np;v++) if (lp_tier0_codepoint(T0,&scratch.v[v])<0)
                    lp_idmap_put(rec[k],&scratch.v[v],NULL);
            }
            done[k]=end;
        }
    }
    free(done);

    /* RESOLVE supplies full frequencies or fails the turn. No composed keys
     * means no frequency evidence. This comparison uses postings and
     * claim walks only, never the size of the structural context map. */
    double *hold = calloc((size_t)n, sizeof(double)), *walks = calloc((size_t)n, sizeof(double)), *score = calloc((size_t)n, sizeof(double));
    for (int k = 0; k < n; k++) {
        size_t cnt = lp_idmap_count(rec[k]); double norm = sqrt((double)(cnt ? cnt : 1));
        for (int j = 0; j < st->npos; j++) {
            if (!st->composed[j] || st->oov_occ[j] || st->role[j] <= 0.0 || lp_id_eq(&st->occ[j], fc->word)) continue;
            if (lp_prompt_first(st,&st->occ[j])!=j) continue;
            double info = st->df_ready ? log((1.0 + st->df_max) / (1.0 + st->df[j])) : 0.0;
            if (info > 0.0 && lp_idmap_find(rec[k], &st->occ[j]) >= 0) hold[k] += st->role[j] * info;
            for (size_t i = 0; i < cnt; i++) walks[k] += st->role[j] * visits(st, lp_idmap_key(rec[k], i), j);
        }
        hold[k] /= norm; walks[k] /= norm;
        int rank = cl[k].position > 0 ? cl[k].position : k + 1;
        score[k] = -log((double)rank) + hold[k];
    }

    double *prev = calloc((size_t)n, sizeof(double)); double ptotal = 0.0;
    if (st->lexical.has_usage) {
        int64_t *uses = calloc((size_t)n, sizeof(int64_t));
        if (n && require_probes(st,1)) {
            standings_of_ids(st->pg, ends, n, st->witness_scope, st->nwitness_scope, st->witness_scoped, NULL, uses, NULL);
            st->trips++;
            st->work.db_probes++;
        }
        for (int branch = 0; branch < n; branch++) { prev[branch] = (double)uses[branch]; ptotal += prev[branch]; }
        free(uses);
    } else if (fw->prevalence[0]) {
        keys.n=branch.n=0;
        for (int k=0;k<n;k++) {
            size_t np=fork_parts(st->rd,&ends[k],&scratch);
            for (size_t v=0;v<np;v++) {
                lp_id child=scratch.v[v];
                if (lp_id_eq(&child,fc->word) || lp_tier0_codepoint(T0,&child)>=0) continue;
                lp_push(&keys,child); lp_push(&branch,k);
            }
        }
        Ids pv={0};
        for (size_t at=0;at<keys.n;) {
            size_t len=keys.n-at; if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
            int n2=0;
            Hold *h2=holds_both_scoped(st->pg,keys.v+at,(int)len,fc->word,
                st->witness_scope,st->nwitness_scope,st->witness_scoped,&n2);
            st->trips++;
            for (int r=0;r<n2;r++) {
                int src=h2[r].src;
                if (src<0 || (size_t)src>=len || !h2[r].claim || !h2[r].stood) continue;
                size_t pos=at+(size_t)src;
                path_into(&pv,lp_path_of(h2[r].path,(size_t)h2[r].path_len));
                if (pv.n!=(fw->prevalence_pair?2:3) || !lp_id_eq(&pv.v[0],fc->word) ||
                    (!fw->prevalence_pair && !lp_id_eq(&pv.v[1],&fw->id.prevalence)) ||
                    !lp_id_eq(&pv.v[pv.n-1],&keys.v[pos])) continue;
                prev[branch.v[pos]]+=(double)h2[r].matches; ptotal+=(double)h2[r].matches;
            }
            holds_free(h2,n2); at+=len;
        }
        lp_vec_free(&pv);
    }
    if (ptotal > 0.0) for (int k = 0; k < n; k++) score[k] = log((1.0 + prev[k]) / (1.0 + ptotal)) + hold[k];

    double *inlang = calloc((size_t)n, sizeof(double));
    if (st->nlang) {
        Ids sub={0};
        keys.n=branch.n=0;
        for (int k=0;k<n;k++) {
            size_t np=fork_parts(st->rd,&ends[k],&scratch);
            for (size_t v=0;v<np;v++) if (lp_tier0_codepoint(T0,&scratch.v[v])<0) {
                lp_push(&keys,scratch.v[v]); lp_push(&branch,k);
            }
        }
        reader_prefetch_direct(st->rd,keys.v,keys.n);
        size_t words=0;
        for (size_t i=0;i<keys.n;i++) {
            size_t ns=fork_parts(st->rd,&keys.v[i],&sub), atoms=0;
            while (atoms<ns && lp_tier0_codepoint(T0,&sub.v[atoms])>=0) atoms++;
            if (!ns || atoms!=ns) continue;
            keys.v[words]=keys.v[i]; branch.v[words++]=branch.v[i];
        }
        lp_vec_free(&sub);
        size_t *known=calloc((size_t)n,sizeof *known);
        for (size_t at=0;at<words;) {
            size_t len=words-at; if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
            WordLanguage *flags=calloc(len,sizeof *flags);
            word_languages(st,keys.v+at,(int)len,flags);
            for (size_t i=0;i<len;i++) if (flags[i].known) {
                int k=branch.v[at+i];
                known[k]++; inlang[k]+=flags[i].matches;
            }
            free(flags); at+=len;
        }
        for (int k=0;k<n;k++) if (known[k]) inlang[k]/=(double)known[k];
        free(known);
    }
    lp_vec_free(&keys); lp_vec_free(&branch); lp_vec_free(&scratch);

    int best = 0;
    for (int k = 1; k < n; k++) {
        double tol = fw->sure * sqrt((walks[k] + walks[best]) / 4.0);
        if (inlang[k] > inlang[best] || (inlang[k] == inlang[best] && (score[k] > score[best] || (score[k] == score[best] && walks[k] > walks[best] + tol))))
            best = k;
    }
    int told = 0;
    for (int k = 0; k < n; k++) {
        if (k != best && (inlang[best] > inlang[k] || (inlang[best] == inlang[k] && (score[best] > score[k] || walks[best] > walks[k] + fw->sure * sqrt((walks[k] + walks[best]) / 4.0)))))
            told++;
    }
    int pick = told == n - 1 ? best : -1;
    fc->last_hold = (int)(hold[best] * 1000 + 0.5); fc->last_n = n;
    for (int k = 0; k < n; k++) lp_idmap_free(rec[k]);
    free(rec); free(ends); free(hold); free(walks); free(score); free(inlang); free(prev);
    return pick;
}

int chain_from(State *st, const lp_id *word, const lp_id *reading, lp_id *answer, ClaimStanding *last){
    int alt; ForkCtx fc = { st, word, 0, 0 };
    int steps = chain_follow(st->pg, st->rd, (Firmware *)st->fw, word, reading, NULL, fork_choice, &fc, answer, last, &alt);
    return alt >= 0 && steps > 0;
}
