/* What follows a phrase, counted by occurrence across every source. Part of the pull, in the engine; the database only
 * fetches paths.
 *   1. The phrase is decomposed on the client into the IDs of its constituents (UAX #29, tier 0 perf-cache).
 *   2. Every path holding them is fetched through the container index and scanned (SIMD) for what follows the run.
 *   3. Leaf to trunk: the parents of those paths, then theirs, one set-based fetch per level, each node once.
 *   4. Trunk to leaf: a node occurs as often as the sum over its parents of the parent's occurrences times the times
 *      the parent holds it, runs included; a sentence repeated in fifty books counts fifty times.
 *   5. Every continuation is weighted by the occurrences of the path it came from. */
#include "engine.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Once all parent edges are known, propagate multiplicities from the
 * complete set of trunks. Every edge is consumed once, including shared
 * children reached at different heights. */
typedef struct { size_t child; uint64_t times; } Down;
typedef struct { lp_vec(Down) down; size_t pending; uint64_t occ; } DNode;
static int count_occurrences(lp_idmap *d){
    lp_vec(size_t) ready={0};
    size_t n=lp_idmap_count(d);
    for (size_t i=0;i<n;i++) {
        DNode *node=lp_idmap_at(d,i);
        if (!node->pending) { node->occ=1; lp_push(&ready,i); }
    }
    for (size_t i=0;i<ready.n;i++) {
        const DNode *parent=lp_idmap_at(d,ready.v[i]);
        for (size_t j=0;j<parent->down.n;j++) {
            const Down *edge=parent->down.v+j;
            DNode *child=lp_idmap_at(d,edge->child);
            if (edge->times && parent->occ>(UINT64_MAX-child->occ)/edge->times) {
                lp_vec_free(&ready);
                fputs("fills: occurrence count exceeds uint64\n",stderr);
                return 0;
            }
            child->occ+=parent->occ*edge->times;
            if (!--child->pending) lp_push(&ready,edge->child);
        }
    }
    int ok=ready.n==n;
    lp_vec_free(&ready);
    if (!ok) fputs("fills: cycle in the stored containment graph\n",stderr);
    return ok;
}
typedef struct { uint64_t occ, paths; } Acc;
typedef struct { lp_id id; Acc a; } Followed;
static int by_occ(const void *a, const void *b){
    const Followed *x=a,*y=b;
    if (x->a.occ!=y->a.occ) return x->a.occ<y->a.occ ? 1 : -1;
    return lp_id_cmp(&x->id,&y->id);
}

static int fills(PGconn *leased, FILE *report,const char *conninfo, Ctx *ctx, const char *phrase_text, int limit);
int lp_query_fills(PGconn *leased,FILE *report,int argc,char **argv){
    const char *conninfo = laplace_db(), *t0p = NULL; int limit = 0;
    int a = opts(argc, argv, (const Opt[]){ { .flag = "-d", .kind = 's', .at = &conninfo }, { .flag = "-n", .kind = 'i', .at = &limit }, { .flag = "-t", .kind = 's', .at = &t0p }, { 0 } });
    if (a >= argc || limit<0) { fprintf(stderr, "usage: laplace fills [-d conninfo] [-n N] phrase\n"); return 2; }
    if(!leased)tier0_open(t0p);
    table_init();
    Ctx *ctx=lp_text_new(T0);
    int rc=fills(leased,report,conninfo,ctx,argv[a],limit);
    lp_text_free(ctx);
    return rc;
}
int cmd_fills(int argc,char **argv){return lp_query_fills(NULL,stdout,argc,argv);}

static int fills(PGconn *leased, FILE *report,const char *conninfo, Ctx *ctx, const char *phrase_text, int limit){
    double T = now();
    /* 1. the phrase's constituents, computed on the client */
    /* A one-segment trunk collapses to its child. Reading that trunk's
     * parts would search for codepoints instead of a word occurrence. */
    size_t bytes=strlen(phrase_text), np=0;
    if (!bytes) { fputs("fills: an empty phrase has no occurrences\n",stderr); return 2; }
    lp_id *ph=lp_alloc(bytes*sizeof *ph);
    text_occurrences(ctx,(const uint8_t *)phrase_text,bytes,ph,bytes,&np);
    if (!np || np>bytes) { lp_free(ph); fputs("fills: invalid occurrence coverage\n",stderr); return 2; }

    PGconn *pg=leased?leased:db_read(conninfo);
    lp_idmap *d = lp_idmap_sized(sizeof(DNode)), *acc = lp_idmap_sized(sizeof(Acc));
    typedef struct { size_t node; lp_id *f; size_t nf; } Cont; lp_vec(Cont) conts = { 0 };

    /* 2. containers and what follows the phrase in each */
    double t = now();
    /* index keys: the phrase's compositions, never its separators (a lone codepoint such as ' ' is in nearly every
     * path); the SIMD scan below still checks the exact run, separators included */
    Ids keys = { 0 }; for (size_t i = 0; i < np; i++) if (table_find(&ph[i])) lp_push(&keys, ph[i]);
    if (!keys.n) for (size_t i = 0; i < np; i++) lp_push(&keys, ph[i]);
    Args a = { 0 }; arg_ids(&a, keys.v, keys.n);
    PGresult *r = db_call(pg, LP_SQL_CONTAINERS_DEFAULT, &a);
    Ids front = { 0 };
    int rc=1;
    Followed *f=NULL;
    if(!r)goto cleanup;
    for (int i = 0; i < PQntuples(r); i++) {
        lp_path p = col_path(r, i, 1);
        size_t k = lp_path_follows(p, ph, (size_t)np, NULL, 0);
        if (!k) continue;
        lp_id *out = lp_alloc(sizeof *out * k);
        lp_path_follows(p, ph, (size_t)np, out, k);
        bool fresh;
        size_t node=lp_idmap_put(d,col_id(r,i,0),&fresh);
        if (!fresh) { lp_free(out); continue; }
        lp_push(&conts,(Cont){node,out,k});
        lp_push(&front,*col_id(r,i,0));
    }
    size_t direct = conts.n; PQclear(r); double t_cont = now() - t;

    /* 3. leaf to trunk */
    t = now(); int levels = 0; uint64_t fetched = 0;
    while (front.n) {
        levels++; Ids next = { 0 };
        for (size_t i0 = 0; i0 < front.n; i0 += DB_ID_WINDOW) {
            size_t k = front.n - i0 < DB_ID_WINDOW ? front.n - i0 : DB_ID_WINDOW;
            args_reset(&a); arg_ids(&a, front.v + i0, k);
            PGresult *q = db_call(pg, LP_SQL_FILLS, &a);
            if(!q){lp_vec_free(&next);goto cleanup;}
            fetched += (uint64_t)PQntuples(q);
            for (int j = 0; j < PQntuples(q); j++) {
                bool fresh;
                size_t pidx=lp_idmap_put(d,col_id(q,j,0),&fresh);
                if (fresh) lp_push(&next,*col_id(q,j,0));
                int64_t ci=lp_idmap_find(d,col_id(q,j,1));
                int64_t times=col_i64(q,j,2);
                if (ci<0 || times<=0) {
                    fputs("fills: invalid child or multiplicity from laplace_fills\n",stderr);
                    PQclear(q); lp_vec_free(&next); goto cleanup;
                }
                DNode *parent=lp_idmap_at(d,pidx),*child=lp_idmap_at(d,(size_t)ci);
                lp_push(&parent->down,((Down){(size_t)ci,(uint64_t)times}));
                child->pending++;
            }
            PQclear(q);
        }
        fprintf(stderr, "  level %d: %zu nodes looked up, %zu new parents, %.1f ms\n", levels, front.n, next.n, (now() - t) * 1000);
        lp_vec_free(&front); front = next;
    }
    double t_up = now() - t;

    /* 4 and 5 */
    t = now();
    if (!count_occurrences(d)) goto cleanup;
    for (size_t i = 0; i < conts.n; i++) {
        uint64_t w=((DNode *)lp_idmap_at(d,conts.v[i].node))->occ;
        for (size_t j=0;j<conts.v[i].nf;j++) {
            Acc *x=lp_idmap_get(acc,&conts.v[i].f[j],NULL);
            if (w>UINT64_MAX-x->occ || x->paths==UINT64_MAX) {
                fputs("fills: successor count exceeds uint64\n",stderr);
                goto cleanup;
            }
            x->occ+=w;
            x->paths++;
        }
    }
    size_t nacc = lp_idmap_count(acc); f = malloc(sizeof(Followed) * (nacc + 1));
    for (size_t i = 0; i < nacc; i++) { f[i].id = *lp_idmap_key(acc, i); f[i].a = *(Acc *)lp_idmap_at(acc, i); }
    lp_sort(f, nacc, sizeof(Followed), by_occ);
    double t_w = now() - t;

    /* -n is an explicit presentation request. Aggregation is complete
     * before applying it and the default renders all distinct successors. */
    Reader *rd=reader_new(pg);
    size_t shown=limit && (size_t)limit<nacc ? (size_t)limit : nacc;
    Ids display={0};
    for (size_t i=0;i<shown;i++) lp_push(&display,f[i].id);
    reader_prefetch(rd,display.v,display.n,0); lp_vec_free(&display);
    fprintf(report,"%-24s %14s %10s\n","follows","occurrences","paths");
    for (size_t i=0;i<shown;i++) {
        char *tx=reader_text(rd,&f[i].id,0);
        fprintf(report,"%-24s %14llu %10llu\n",tx,(unsigned long long)f[i].a.occ,(unsigned long long)f[i].a.paths);
        free(tx);
    }
    if (shown<nacc) fprintf(report,"showing %zu of %zu distinct continuations\n",shown,nacc);
    reader_free(rd);
    fprintf(report,"\n%zu paths hold the phrase; %d levels up to the trunks, %zu nodes, %llu parent paths fetched\n", direct, levels, lp_idmap_count(d), (unsigned long long)fetched);
    fprintf(report,"containers %.1f ms   leaf to trunk %.1f ms   weighting %.2f ms   total %.1f ms\n", t_cont * 1000, t_up * 1000, t_w * 1000, (now() - T) * 1000);
    rc=0;
cleanup:
    for (size_t i=0;i<lp_idmap_count(d);i++) lp_vec_free(&((DNode *)lp_idmap_at(d,i))->down);
    for (size_t i = 0; i < conts.n; i++) lp_free(conts.v[i].f);
    lp_vec_free(&conts); lp_vec_free(&keys); lp_vec_free(&front); args_free(&a); lp_idmap_free(d); lp_idmap_free(acc); free(f); lp_free(ph);
    if(!leased)PQfinish(pg);
    return rc;
}
