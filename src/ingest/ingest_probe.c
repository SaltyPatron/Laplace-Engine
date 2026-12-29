#include "ingest_internal.h"
#include "zip_input.h"
#include <sys/statvfs.h>
#include <time.h>
#ifdef _WIN32
#include <process.h>
#endif
/* ---- recomposition: an entity back to its bytes, from the node table and tier 0 */
typedef struct { uint8_t *b; size_t n, cap; } Buf;
static int expand(const lp_id *id, Buf *o){
    int64_t cp = lp_tier0_codepoint(T0, id);
    if (cp >= 0) {
        if (o->n + 4 > o->cap) { o->cap = (o->n + 4) * 2; o->b = xrealloc(o->b, o->cap); }
        o->n += lp_utf8_put((uint32_t)cp, o->b + o->n);
        return 1;
    }
    Node *x = table_find(id); if (!x) return 0;
    for (uint32_t v = 0; v < x->nv; v++) for (uint32_t r = 0; r < VRUN(VTX[x->voff + v].m); r++) if (!expand(&VTX[x->voff + v].id, o)) return 0;
    return 1;
}

/* Every composition a batch made, by tier: whether the database holds it already (recorded, in the real tables or the
 * stage) or it would be new, how many parts it has, and its text (a claim or tuple as its parts). Nothing is written:
 * laplace ingest --entities, on a sample, shows what a recipe would record before anything is loaded. */
/* What this source has staged, every ID of it, kept here (the client knows what it wrote; the database is not asked):
 * a node an earlier batch staged is marked recorded before the next batch is loaded, so neither it nor anything under
 * it is staged again, and the stage holds each node of the source once. Kept by this process, which forks each batch's
 * writer: it is marked before the fork. */
static void show_tuple(const lp_id *id);
void show_entities(PGconn **pg_slot, const char *conninfo, int ask, int paths){
    uint64_t n = 0; TABLE_EACH(x) n++; if (!n) return;
    lp_id *ids = malloc(sizeof(lp_id) * n); Node **of = malloc(sizeof(Node *) * n); uint64_t k = 0; TABLE_EACH(x) { ids[k] = x->id; of[k++] = x; }
    PGconn *pg = ask ? ingest_pg_try(pg_slot, conninfo) : NULL;
    uint8_t *hit = pg ? lp_db_recorded_ids(&pg, 1, ids, n) : NULL;
    uint64_t by[17][2] = { { 0 } };
    for (int t = 0; t <= 16; t++) for (uint64_t i = 0; i < n; i++) { Node *x = of[i]; if ((x->tier < 16 ? x->tier : 16) != t) continue;
        int rec = hit && hit[i]; by[t][rec]++;
        /* A rendered label alone cannot distinguish alternate nestings.
         * Pair --entities with --trunks for ordered, run-preserving paths. */
        if (paths) {
            char id[33]; id_text(&x->id, id);
            printf("path\t%s\t%u", id, (unsigned)x->tier);
            for (uint32_t v = 0; v < x->nv; ++v) {
                id_text(&VTX[x->voff + v].id, id);
                printf("\t%s*%u", id, (unsigned)VRUN(VTX[x->voff + v].m));
            }
            putchar('\n');
        }
        printf("  tier %-2d %-9s %4u parts   ", x->tier, !hit ? "" : rec ? "recorded" : "new", x->len);
        if (x->kind & ((1u << LP_KIND_CLAIM) | (1u << LP_KIND_TUPLE))) show_tuple(&x->id);
        else {
            Buf o = { 0 }; expand(&x->id, &o);
            size_t m = o.n > 160 ? 160 : o.n;
            while (m && m < o.n && (o.b[m] & 0xc0) == 0x80) --m;
            for (size_t j = 0; j < m; j++) putchar(o.b[j] == '\n' ? ' ' : o.b[j]);
            if (o.n > m) printf("...");
            free(o.b);
        }
        putchar('\n'); }
    printf("  entities: %'llu", (unsigned long long)n);
    if (hit) { uint64_t nn = 0, nr = 0; for (int t = 0; t <= 16; t++) { nn += by[t][0]; nr += by[t][1]; } printf(", %'llu new, %'llu recorded", (unsigned long long)nn, (unsigned long long)nr); }
    printf("; by tier:"); for (int t = 0; t <= 16; t++) if (by[t][0] + by[t][1]) printf(" %d:%llu", t, (unsigned long long)(by[t][0] + by[t][1])); putchar('\n');
    free(ids); free(of); free(hit);
}

/* Directories are walked for every file under them. */
char **paths; const Source **path_of; int npaths; static int cpaths; const Source *walking;
void add_path(const char *p){
    if (npaths == cpaths) { cpaths = cpaths ? cpaths * 2 : 1024; paths = xrealloc(paths, sizeof(char *) * cpaths); path_of = xrealloc(path_of, sizeof(Source *) * cpaths); }
    char *s = strdup(p); for (char *q = s; *q; q++) if (*q == '\\') *q = '/';
    path_of[npaths] = walking; paths[npaths++] = s;
}

/* ---- ignore files (a source's `ignore NAME`): what gitignore(5) says of the files beside and below one. A line is a
 * pattern; `#` begins a comment line and `!` turns a pattern into one that takes a file back; a pattern ending in `/`
 * is of directories only; one with a `/` before its end is matched against the path from the ignore file's directory,
 * one without against a file's own name at any depth. `*`, `?` and `[...]` stay within a path component, `**` crosses
 * them. The last pattern that matches decides, and the files of a deeper directory are decided after a shallower
 * one's. A directory that is not the source is not walked, so nothing under it is taken back. */
typedef struct { char *pat; int neg, dir, anchored; } IgLine;
typedef struct { char *base; size_t nb; IgLine *line; int n; } IgFile;
static IgFile *ig; static int nig;
static void ig_reset(void){ for (int i = 0; i < nig; i++) { for (int j = 0; j < ig[i].n; j++) free(ig[i].line[j].pat); free(ig[i].line); free(ig[i].base); } free(ig); ig = NULL; nig = 0; }
static void ig_load(const char *dir, const char *name){
    char p[4096]; snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "r"); if (!f) return;
    ig = xrealloc(ig, sizeof *ig * (size_t)(nig + 1)); IgFile *g = &ig[nig++];
    g->base = strdup(dir); g->nb = strlen(dir); g->line = NULL; g->n = 0;
    for (char *q = g->base; *q; q++) if (*q == '\\') *q = '/';
    char ln[4096];
    while (fgets(ln, sizeof ln, f)) {
        size_t l = strcspn(ln, "\r\n"); ln[l] = 0;
        while (l && (ln[l - 1] == ' ' || ln[l - 1] == '\t') && !(l >= 2 && ln[l - 2] == '\\')) ln[--l] = 0;
        char *s = ln; if (!*s || *s == '#') continue;
        IgLine x = { 0 };
        if (*s == '!') { x.neg = 1; s++; } else if (*s == '\\' && (s[1] == '!' || s[1] == '#')) s++;
        l = strlen(s); if (l && s[l - 1] == '/') { x.dir = 1; s[--l] = 0; }
        if (!l) continue;
        x.anchored = strchr(s, '/') != NULL; if (*s == '/') s++;
        x.pat = strdup(s);
        g->line = xrealloc(g->line, sizeof *g->line * (size_t)(g->n + 1)); g->line[g->n++] = x;
    }
    fclose(f);
}
/* gitignore's wildcards: 0 when the string matches */
static int ig_set(const char **pp, char c){
    const char *p = *pp + 1; int neg = 0, hit = 0;
    if (*p == '!' || *p == '^') { neg = 1; p++; }
    for (int first = 1; *p && (*p != ']' || first); first = 0) {
        char lo = *p == '\\' && p[1] ? *++p : *p; p++; char hi = lo;
        if (*p == '-' && p[1] && p[1] != ']') { p++; hi = *p == '\\' && p[1] ? *++p : *p; p++; }
        if (c >= lo && c <= hi) hit = 1;
    }
    if (*p != ']') return -1;
    *pp = p; return hit != neg;
}
static int ig_match(const char *p, const char *s){
    for (; *p; p++, s++) {
        if (*p == '*' && p[1] == '*' && (p[2] == '/' || !p[2])) {
            const char *q = p[2] ? p + 3 : p + 2;
            if (!*q) return 0;                                                 /* trailing **: everything below */
            for (const char *t = s; ; t++) { if ((t == s || t[-1] == '/') && !ig_match(q, t)) return 0; if (!*t) return 1; }
        }
        if (*p == '*') { for (const char *t = s; ; t++) { if (!ig_match(p + 1, t)) return 0; if (!*t || *t == '/') return 1; } }
        if (!*s) return 1;
        if (*p == '?') { if (*s == '/') return 1; continue; }
        if (*p == '[') { const char *q = p; int r = ig_set(&q, *s); if (r < 0) { if (*s != '[') return 1; continue; } if (!r || *s == '/') return 1; p = q; continue; }
        if (*p == '\\' && p[1]) p++;
        if (*p != *s) return 1;
    }
    return *s != 0;
}
static int ignored(const char *path, int is_dir){
    int out = 0;
    for (int i = 0; i < nig; i++) {
        IgFile *g = &ig[i];
        if (strncmp(path, g->base, g->nb) || path[g->nb] != '/') continue;
        const char *rel = path + g->nb + 1, *nm = strrchr(rel, '/'); nm = nm ? nm + 1 : rel;
        for (int j = 0; j < g->n; j++) { IgLine *x = &g->line[j];
            if (x->dir && !is_dir) continue;
            if (!ig_match(x->pat, x->anchored ? rel : nm)) out = !x->neg; }
    }
    return out;
}
static int walk_cb(const char *p, const struct stat *st, int type, struct FTW *fw){
    const char *b = p + fw->base;
    char path[4096]; snprintf(path, sizeof path, "%s", p); for (char *q = path; *q; q++) if (*q == '\\') *q = '/';
    size_t pl = strlen(path); while (pl > 1 && path[pl - 1] == '/') path[--pl] = 0;
    if (type == FTW_D && b[0] == '.' && fw->level > 0) return FTW_SKIP_SUBTREE;          /* hidden directories */
    const char *ign = walking && walking->ignore[0] ? walking->ignore : NULL;
    if (type == FTW_D) {
        if (ign && fw->level > 0 && ignored(path, 1)) return FTW_SKIP_SUBTREE;
        if (ign) ig_load(path, ign);
        return FTW_CONTINUE;
    }
    if (type == FTW_F && b[0] != '.' && st->st_size > 0 && !(ign && ignored(path, 0))) add_path(p);
    return FTW_CONTINUE;
}
/* What a source is on disk: every file under where it was found, or the files its patterns name, a directory among
 * them walked for every file under it. */
void walk_dir(const char *dir){ ig_reset(); nftw(dir, walk_cb, 64, FTW_PHYS | FTW_ACTIONRETVAL); ig_reset(); }
void source_walk(const Source *sc){
    if (!sc->nfiles) { walk_dir(sc->found); return; }
    for (int z = 0; z < sc->nfiles; z++) { glob_t g; if (glob(sc->files[z], 0, NULL, &g)) continue;
        for (size_t y = 0; y < g.gl_pathc; y++) {
            if (os_is_dir(g.gl_pathv[y])) walk_dir(g.gl_pathv[y]); else add_path(g.gl_pathv[y]); }
        globfree(&g); }
}

/* Claims render composed text directly; cache-only references render their
 * list and canonical identifier from the same immutable mapping. */
int tsv_claims;                                                        /* --claims-tsv: a claim a line, its parts between tabs */
static void put(Buf *o, const void *s, size_t n){ if (o->n + n > o->cap) { o->cap = (o->n + n) * 2 + 16; o->b = xrealloc(o->b, o->cap); } memcpy(o->b + o->n, s, n); o->n += n; }
static void part_text(const lp_id *id, Buf *o){
    Buf t = { 0 }; expand(id, &t);
    if (t.n || !HW) { if (t.n) put(o, t.b, t.n); free(t.b); return; }
    free(t.b);
    int64_t at = lp_highway_slot(HW, NULL, id); const char *ln = "type";
    if (at >= 0) for (size_t i = 0; i < HW->nlists; i++) if ((size_t)at >= HW->list[i].first && (size_t)at < (size_t)HW->list[i].first + HW->list[i].count) ln = HW->list[i].name;
    if (!tsv_claims) { put(o, "<", 1); put(o, ln, strlen(ln)); put(o, ">", 1); return; }
    const lp_list *list=at>=0 ? lp_highway_list(HW,ln) : NULL;
    const char *k=list ? lp_highway_identifier(HW,list,(uint32_t)at-list->first) : NULL;
    put(o, ln, strlen(ln)); put(o, ":", 1);
    if (k) put(o, k, strlen(k));
    else { char h[32]; int hn = snprintf(h, sizeof h, "#%lld", (long long)(at >= 0 ? at - (int64_t)lp_highway_list(HW, ln)->first : -1)); put(o, h, (size_t)hn); }
}
static void tuple_text(const lp_id *id, Buf *o){
    Node *c = table_find(id); if (!c) { expand(id, o); return; }
    int first = 1; put(o, "[", 1);
    for (uint32_t v = 0; v < c->nv; v++) for (uint32_t r = 0; r < VRUN(VTX[c->voff + v].m); r++) {
        if (!first) put(o, ", ", 2); first = 0;
        if (VSAID(VTX[c->voff + v].m) == LP_SAID_TUPLE && table_find(&VTX[c->voff + v].id)) tuple_text(&VTX[c->voff + v].id, o);
        else part_text(&VTX[c->voff + v].id, o); }
    put(o, "]", 1);
}
static void show_tuple(const lp_id *id){ Buf o = { 0 }; tuple_text(id, &o); fwrite(o.b, 1, o.n, stdout); free(o.b); }
/* --claims-tsv: one line a claim (claim) or a tuple a record holds besides (held): kind, position, score, then each part as
 * text (a tuple part bracketed as above); a tab, a line end or a backslash in a part is written \t, \n, \r, \\. Every
 * line of this kind begins with its kind and a tab. A record line includes its
 * native ID and display text, including records which state no claims. */
void write_tsv_escaped(FILE *out, const uint8_t *b, size_t n){
    for (size_t i = 0; i < n; i++) switch (b[i]) { case '\t': fputs("\\t", out); break; case '\n': fputs("\\n", out); break;
        case '\r': fputs("\\r", out); break; case '\\': fputs("\\\\", out); break; default: fputc(b[i],out); }
}
void tsv_escaped(const uint8_t *b, size_t n){write_tsv_escaped(stdout,b,n);}
static void tsv_tuple(const char *kind, const lp_id *id, unsigned position, double score){
    Node *c = table_find(id); if (!c) return;
    printf("%s\t%u\t%.6g", kind, position, score);
    for (uint32_t v = 0; v < c->nv; v++) for (uint32_t r = 0; r < VRUN(VTX[c->voff + v].m); r++) {
        Buf o = { 0 };
        if (VSAID(VTX[c->voff + v].m) == LP_SAID_TUPLE && table_find(&VTX[c->voff + v].id)) tuple_text(&VTX[c->voff + v].id, &o);
        else part_text(&VTX[c->voff + v].id, &o);
        putchar('\t'); tsv_escaped(o.b, o.n); free(o.b); }
    putchar('\n');
}
static void tsv_held(const lp_id *id, int depth){
    Node *c = table_find(id); if (!c || depth > 6) return;
    for (uint32_t v = 0; v < c->nv; v++) { uint64_t said = VSAID(VTX[c->voff + v].m);
        if (said == LP_SAID_TUPLE) tsv_tuple("held", &VTX[c->voff + v].id, 0, 1.0);
        else if (said == LP_SAID_RECORD) tsv_held(&VTX[c->voff + v].id, depth + 1); }
}
void tsv_record(const lp_id *id, unsigned position){
    char hex[33]; Buf display={0}; id_text(id,hex); part_text(id,&display);
    printf("record\t%u\t1\t%s\t",position,hex);
    tsv_escaped(display.b,display.n); putchar('\n'); free(display.b);
}
/* What a record holds besides its claims: the things and specifics said with them, and the records inside it. */
static void show_held(const lp_id *id, int depth){
    Node *c = table_find(id); if (!c || depth > 6) return;
    for (uint32_t v = 0; v < c->nv; v++) { uint64_t said = VSAID(VTX[c->voff + v].m);
        if (said == LP_SAID_TUPLE) { printf("%*s+ ", depth * 2 + 2, ""); show_tuple(&VTX[c->voff + v].id); putchar('\n'); }
        else if (said == LP_SAID_RECORD) { printf("%*s(\n", depth * 2 + 2, ""); show_held(&VTX[c->voff + v].id, depth + 1); printf("%*s)\n", depth * 2 + 2, ""); } }
}
void show_record_events(const File *file){
    for (uint64_t i = 0; i < file->ev.n; i++) {
        const Event *event = &file->ev.e[i];
        if (tsv_claims) {
            if (event->kind == EV_RECORD) {
                tsv_record(&event->witnessed,event->position);
                tsv_held(&event->witnessed,0);
            } else tsv_tuple("claim",&event->claim,event->position,(double)event->score);
            continue;
        }
        if (event->kind == EV_RECORD) { printf("-- record %u\n", event->position); show_held(&event->witnessed, 0); continue; }
        if (!table_find(&event->claim)) continue;
        show_tuple(&event->claim);
        if (event->position) printf("   #%u", event->position);
        if (event->score != 1.0f) printf("   score %.3g", (double)event->score);
        if (event->run > 1) printf("   games %u", (unsigned)event->run);
        putchar('\n');
    }
}
/* How much a source's files hold, as its recipes would read them (what gzip holds is taken as eight times its size). */
static uint64_t source_bytes(const Source *sc, Recipe *rec, int nrec){
    int from = npaths; const Source *was = walking; walking = sc;
    source_walk(sc);
    walking = was; uint64_t sum = 0;
    int count;
    File *files = ingest_inputs(from, rec, nrec, &count, 1);
    for (int i = 0; i < count; i++) sum += input_bytes(&files[i]);
    release_inputs(files, count);
    for (int i = from; i < npaths; i++) free(paths[i]);
    npaths = from; return sum;
}
/* A source's files its recipes read, in the order they are read: what refers to another recipe's keys after it, and
 * otherwise by name, so that whatever is made of them in order comes out the same on any machine. */
typedef struct { char *path;Recipe *recipe; } OrderedSourceFile;
static int by_depth(const void *x,const void *y){
    const OrderedSourceFile *a=x,*b=y;size_t da=lp_say_file_dependency(a->recipe,a->path),db=lp_say_file_dependency(b->recipe,b->path);
    return da!=db?(da<db?-1:1):strcmp(a->path,b->path);
}
int source_files(const Source *sc, Recipe *rec, int nrec, char ***out, Recipe ***of){
    int from = npaths; const Source *was = walking; walking = sc;
    source_walk(sc);
    int n=0;OrderedSourceFile *selected=malloc((size_t)(npaths-from+1)*sizeof *selected);
    for(int i=from;i<npaths;i++){
        Recipe *recipe=recipe_for(rec,nrec,paths[i],sc);
        if(recipe)selected[n++]=(OrderedSourceFile){paths[i],recipe};else free(paths[i]);
    }
    npaths=from;lp_sort(selected,(size_t)n,sizeof *selected,by_depth);
    char **p=malloc((size_t)(n+1)*sizeof *p);Recipe **r=malloc((size_t)(n+1)*sizeof *r);
    for(int i=0;i<n;i++){p[i]=selected[i].path;r[i]=selected[i].recipe;}p[n]=NULL;r[n]=NULL;free(selected);
    walking = was; *out = p; *of = r; return n;
}
/* Explicit admission of an existing artifact. Generation and deployment never call this. */
int ingest_highway(const char *conninfo, const char *t0p, int threads, int do_load){
    double t=now(); tier0_open(t0p);
    if (threads<=0) threads=omp_get_max_threads();
    omp_set_num_threads(threads); table_init(); ctx_open(threads);
    const lp_highway *h=lp_highway_map(NULL);
    if (!h) { fprintf(stderr,"cannot map existing highway at %s; rejected before database access\n",lp_highway_path()); return 1; }
    uint64_t types=0,wrong=0;
    /* The canonical Native UAX tree reconstructs every identifier's closure.
     * No corpus file, private dump, or database is needed for validation. */
    for (size_t li=0; li<h->nlists; li++) {
        const lp_list *list=h->list+li;
        #pragma omp parallel for reduction(+:types,wrong) schedule(dynamic,256)
        for (uint32_t slot=0; slot<list->count; slot++) {
            const lp_tier0_record *expected=lp_highway_at(h,list,slot);
            if (!expected) continue; /* frozen, unassigned tombstone */
            const char *const *identifier; size_t np=lp_highway_identifier_parts(h,list,slot,&identifier);
            if (!np) { wrong++; continue; }
            Ref stack[8],*parts=np<=8 ? stack : malloc(np*sizeof *parts);
            if (!parts) { wrong++; continue; }
            for (size_t i=0; i<np; i++) parts[i]=text_ref(CTX[omp_get_thread_num()],(const uint8_t *)identifier[i],strlen(identifier[i]));
            Ref actual=np==1 ? parts[0] : compose(parts,(uint32_t)np,ref_above(parts,np));
            if (parts!=stack) free(parts);
            types++;
            if (!lp_id_eq(&actual.id,&expected->id) || memcmp(actual.c.m,expected->m,sizeof expected->m)
                || actual.tier!=expected->pad || lp_hilbert4(&actual.c)!=expected->hilbert) wrong++;
        }
    }
    uint64_t n=table_count();
    if (wrong || !types) { fprintf(stderr,"highway rejected before database access: %llu invalid identifiers\n",(unsigned long long)wrong); return 1; }
    if (!do_load) { printf("highway contents validated; no database access: %llu identifiers, %llu compositions\n",(unsigned long long)types,(unsigned long long)n); return 0; }
        extern int load_whole; load_whole = 1; File one = { 0 }; one.path = "the highway's contents"; LoadStats st = { 0 };
        if (load(conninfo, threads, &one, 1, &st)) return 1;
        if (merge(conninfo, threads, &st)) return 1;              /* what the load staged, into the real tables */
        printf("  %-52s %'llu types, %'llu compositions, %'llu entities new, %'llu not as written%s   %.1f s\n", "the highway's contents, as entities", (unsigned long long)types, (unsigned long long)n, (unsigned long long)st.ent_rows, (unsigned long long)wrong, "", now() - t);
    return 0;
}

/* Every source there is, in the order they go in, each in a process of its own with the options given, its output
 * kept in a log of its own. A source none of whose files is here is said so and passed over; a source that fails
 * stops the run, since what comes after it counts on it. What is already recorded is passed over by its bytes, so
 * a run that was cut off is taken up by running it again. */
/* The room left where the database keeps its data, or -1 when that cannot be seen from here (another machine). */
static double room_left(PGconn **pg_slot, const char *conninfo, double *whole_out){
    PGconn *pg = ingest_pg_try(pg_slot, conninfo); double gb = -1;
    if (whole_out) *whole_out = 0;
    if (pg) { char err[512]; PGresult *r = db_call_try(pg, LP_SQL_SHOW_DATA_DIR, NULL, err, sizeof err);
        if (r && PQntuples(r) && !PQgetisnull(r, 0, 0)) {
            struct statvfs v;
            if (!statvfs(col_str(r, 0, 0), &v)) {
                gb = (double)v.f_bavail * (double)v.f_frsize / 1e9;
                if (whole_out) *whole_out = (double)v.f_blocks * (double)v.f_frsize / 1e9;
            }
        }
        PQclear(r); }
    return gb;
}
/* What a source took, measured as it went in: the database's growth over what its files hold, kept in the work
 * directory (room.tsv: source, times), one line a source, the last measure kept. It is a measure, not a forecast:
 * what is recorded once is not recorded again, so no later source is held to it. */
static double db_bytes(PGconn **pg_slot, const char *conninfo){
    PGconn *pg = ingest_pg_try(pg_slot, conninfo); double b = -1;
    if (pg) { char err[512]; PGresult *r = db_call_try(pg, LP_SQL_DB_SIZE_BYTES, NULL, err, sizeof err);
        if (r && PQntuples(r) && !PQgetisnull(r, 0, 0)) b = (double)col_i64(r, 0, 0);
        PQclear(r); }
    return b;
}
static void room_keep(const char *path, const char *source, double times){
    char tmp[4200]; snprintf(tmp, sizeof tmp, "%s.new", path); FILE *o = fopen(tmp, "w"); if (!o) return;
    FILE *f = fopen(path, "r"); char line[512]; size_t n = strlen(source);
    while (f && fgets(line, sizeof line, f)) if (strncmp(line, source, n) || line[n] != '\t') fputs(line, o);
    if (f) fclose(f); fprintf(o, "%s\t%.3f\n", source, times); fclose(o); os_rename(tmp, path);
}
/* `after X` orders a run and asks that X be in: it is no request to read X again, and a bare `laplace ingest` resumes
 * from where an earlier run stopped rather than re-reading recorded trunks. Of the sources marked in check[], which are
 * recorded already: a source is recorded when a witness's trunk begins with its declared name, said as metadata
 * (source_trunk: [its name, its files' trunks]), the same selector laplace forget uses.
 * The trunk's ID is its files' content and cannot be known without reading them; its first vertex can. One query for
 * them all, through the extension's witness skip scan and path reader; no file of any of them is opened. A source
 * that names no record (witness or called) has no trunk and so is never known recorded here: it is ingested. */
static int after_recorded(PGconn **pg_slot, const char *conninfo, const char *t0p, const Source *src, int nsrc, const int *check, int *recorded){
    int n = 0; for (int i = 0; i < nsrc; i++) n += check[i] && source_called(&src[i]) != NULL;
    if (!n) return 0;
    tier0_open(t0p); Ctx *ctx = lp_text_new(T0); lp_id *names = calloc((size_t)n, sizeof *names); int *of = calloc((size_t)n, sizeof *of); n = 0;
    for (int i = 0; i < nsrc; i++) if (check[i] && source_called(&src[i])) { const char *c = source_called(&src[i]); of[n] = i; names[n++] = lp_text_decompose(ctx, (const uint8_t *)c, strlen(c), NULL, NULL).id; }
    lp_text_free(ctx);
    int ok = -1;
    PGconn *pg = ingest_pg_try(pg_slot, conninfo);
    if (!pg) {
        fprintf(stderr, "ingest: cannot connect to substrate database to query recorded prerequisites\n");
    } else {
        Args q = { 0 }; arg_ids(&q, names, (size_t)n); char err[512];
        PGresult *r = db_call_try(pg, LP_SQL_AFTER_RECORDED, &q, err, sizeof err);
        if (r) {
            for (int k = 0; k < PQntuples(r); k++)
                for (int j = 0; j < n; j++)
                    if (lp_id_eq(col_id(r, k, 0), &names[j])) recorded[of[j]] = 1;
            PQclear(r);
            ok = 0;
        } else {
            fprintf(stderr, "ingest: cannot query recorded prerequisites on substrate database: %s\n", err);
        }
        args_free(&q);
    }
    free(names); free(of);
    return ok;
}
static void camp_fail_children(PGconn *pg, const char *run_id, const char *msg) {
    if (!pg || !run_id || !*run_id) return;
    char err[256] = "";
    Args a = {0};
    arg_text(&a, run_id);
    arg_text(&a, (msg && *msg) ? msg : "child ingest process failed");
    PGresult *r = db_call_try(pg, LP_SQL_INGEST_CAMPAIGN_FAIL_CHILDREN, &a, err, sizeof err);
    args_free(&a);
    PQclear(r);
}
static void camp_upsert(PGconn *pg, const char *run_id, const char *label, const char *trace_id,
                        const char *host, long pid, const char *status, const char *phase,
                        int64_t done, int64_t total, int64_t elapsed_ms, const char *error) {
    if (!pg || !run_id || !*run_id) return;
    char pid_s[32], done_s[32], total_s[32], el_s[32], err[256] = "";
    snprintf(pid_s, sizeof pid_s, "%ld", pid);
    snprintf(done_s, sizeof done_s, "%lld", (long long)done);
    snprintf(total_s, sizeof total_s, "%lld", (long long)total);
    snprintf(el_s, sizeof el_s, "%lld", (long long)elapsed_ms);
    Args a = {0};
    arg_text(&a, run_id); arg_text(&a, label); arg_text(&a, trace_id ? trace_id : "");
    arg_text(&a, host); arg_text(&a, pid_s); arg_text(&a, status); arg_text(&a, phase);
    arg_text(&a, done_s); arg_text(&a, total_s); arg_text(&a, el_s); arg_text(&a, error ? error : "");
    PGresult *r = db_call_try(pg, LP_SQL_INGEST_CAMPAIGN_UPSERT, &a, err, sizeof err);
    args_free(&a);
    PQclear(r);
}
static void camp_event(PGconn *pg, const char *run_id, const char *level, const char *phase,
                       const char *kind, const char *source_name, const char *msg) {
    if (!pg || !run_id || !*run_id) return;
    char err[256] = "";
    Args a = {0};
    arg_text(&a, run_id); arg_text(&a, level); arg_text(&a, phase); arg_text(&a, kind);
    arg_text(&a, source_name ? source_name : ""); arg_text(&a, msg); arg_text(&a, "");
    PGresult *r = db_call_try(pg, LP_SQL_INGEST_EVENT_INSERT, &a, err, sizeof err);
    args_free(&a);
    PQclear(r);
}
int ingest_every(int argc, char **argv, Source *src, int nsrc, Recipe *rec, int nrec, const int *want){
    char self[4096]; if (os_self_exe(self, sizeof self) < 0) { perror("os_self_exe"); return 1; }
    const char *work = os_config_var("LAPLACE_WORK");
    setlocale(LC_NUMERIC, "en_US.UTF-8");
    const char *conninfo = laplace_db(), *default_conninfo = conninfo, *t0p = NULL, *cat_label = NULL;
    int loads = 1, plans = 0, allow_opt_in = 0, foundation = 0, no_journal = 0;
    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "-d") && a + 1 < argc) conninfo = argv[a + 1];
        if (!strcmp(argv[a], "-t") && a + 1 < argc) t0p = argv[a + 1];
        if (!strcmp(argv[a], "--category") && a + 1 < argc) cat_label = argv[a + 1];
        if (!strcmp(argv[a], "--foundation")) foundation = 1;
        if (!strcmp(argv[a], "--no-journal")) no_journal = 1;
        if (!strcmp(argv[a], "--no-load") || !strcmp(argv[a], "--plan") || !strcmp(argv[a], "--claims") || !strcmp(argv[a], "--claims-tsv")) loads = 0;
        if (!strcmp(argv[a], "--plan")) plans = 1;
        if (!strcmp(argv[a], "--allow-opt-in")) allow_opt_in = 1;
    }
    /* Campaign journal row in app.ingest_runs when loading multiple sources. */
    PGconn *camp_pg = NULL;
    char camp_id[64] = "", camp_label[128] = "ingest-batch", camp_host[128] = "", camp_trace[128] = "";
    long camp_pid = 0;
#ifdef _WIN32
    camp_pid = (long)_getpid();
#else
    camp_pid = (long)getpid();
#endif
    if (foundation) snprintf(camp_label, sizeof camp_label, "foundation");
    else if (cat_label && *cat_label) snprintf(camp_label, sizeof camp_label, "category:%s", cat_label);
    else if (want) {
        int shown = 0, extra = 0;
        size_t pos = 0;
        camp_label[0] = '\0';
        for (int i = 0; i < nsrc; i++) {
            if (want[i] != 1) continue;
            if (shown < 3) {
                int w = snprintf(camp_label + pos, sizeof camp_label - pos, "%s%s", shown ? ", " : "", src[i].name);
                if (w > 0 && (size_t)w < sizeof camp_label - pos) pos += (size_t)w;
                shown++;
            } else {
                extra++;
            }
        }
        if (extra > 0 && pos < sizeof camp_label - 1)
            snprintf(camp_label + pos, sizeof camp_label - pos, " (+%d)", extra);
        if (!camp_label[0]) snprintf(camp_label, sizeof camp_label, "ingest-batch");
    }
    if (loads && !no_journal) {
        char jerr[512] = "";
        int jconf = 0;
        camp_pg = db_connect_journal(conninfo, conninfo != default_conninfo, &jconf, jerr, sizeof jerr);
        if (!camp_pg && jconf) {
            fprintf(stderr, "ingest campaign: cannot connect to app journal: %s\n", jerr);
            return 1;
        }
        if (camp_pg) {
            const char *er = getenv("LAPLACE_INGEST_RUN_ID");
            if (er && *er && strlen(er) < sizeof camp_id) snprintf(camp_id, sizeof camp_id, "%s", er);
            else {
                uint64_t seed = (uint64_t)time(NULL) ^ ((uint64_t)camp_pid << 32) ^ (uint64_t)(now() * 1e9);
                uint64_t hi = (seed * UINT64_C(0x9e3779b97f4a7c15)) ^ (seed >> 27);
                uint64_t lo = ((seed + 1) * UINT64_C(0xbf58476d1ce4e5b9)) ^ (seed >> 31);
                unsigned char b[16];
                for (int bi = 0; bi < 8; bi++) { b[bi] = (unsigned char)(hi >> (56 - 8 * bi)); b[8 + bi] = (unsigned char)(lo >> (56 - 8 * bi)); }
                b[6] = (unsigned char)((b[6] & 0x0F) | 0x40); b[8] = (unsigned char)((b[8] & 0x3F) | 0x80);
                snprintf(camp_id, sizeof camp_id, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                    b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15]);
            }
            const char *et = getenv("LAPLACE_INGEST_TRACE_ID");
            if (et && *et) snprintf(camp_trace, sizeof camp_trace, "%s", et);
#ifdef _WIN32
            const char *hn = getenv("COMPUTERNAME");
            snprintf(camp_host, sizeof camp_host, "%s", (hn && *hn) ? hn : "local");
#else
            if (gethostname(camp_host, sizeof camp_host - 1) != 0 || !camp_host[0]) snprintf(camp_host, sizeof camp_host, "local");
            camp_host[sizeof camp_host - 1] = 0;
#endif
        }
    }
    /* What a source takes is not its bytes times a ratio: content is recorded once, so what an earlier source measured
     * (bytes the database grew over bytes its files hold, room.tsv) falls as what is recorded covers more of what is read.
     * A source is not begun only when the volume is already left with less than a tenth of itself, and that is said. */
    int short_of_room = 0, short_of_order = 0;
    char roomf[4200]; snprintf(roomf, sizeof roomf, "%s/room.tsv", work && *work ? work : ".");
    /* What the sources named come after, recorded already, is passed over unread; and so is what only it comes after.
     * A bare `laplace ingest` (want == NULL) skips already-recorded non-supersede sources so an interrupted run resumes
     * without re-reading recorded trunks; naming a source explicitly still ingests it as asked. */
    PGconn *probe_pg = NULL;
    int *recorded = calloc((size_t)nsrc, sizeof(int)), *need = calloc((size_t)nsrc, sizeof(int));
    for (int i = 0; i < nsrc; i++) need[i] = want ? (want[i] == 1) : (!src[i].opt_in || allow_opt_in);
    if (loads) {
        int *check = calloc((size_t)(nsrc ? nsrc : 1), sizeof(int));
        int probe_rc = 0;
        if (want) {
            for (int i = 0; i < nsrc; i++) check[i] = (want[i] == 2);
            probe_rc = after_recorded(&probe_pg, conninfo, t0p, src, nsrc, check, recorded);
            if (probe_rc == 0) {
                for (int k = nsrc - 1; k >= 0; k--) if (need[k]) for (int x = 0; x < src[k].nafter; x++) for (int j = 0; j < k; j++)
                    if (!strcmp(src[j].name, src[k].after[x]) && !recorded[j]) need[j] = 1;
            }
        } else {
            for (int i = 0; i < nsrc; i++) check[i] = need[i] && !src[i].supersede;
            probe_rc = after_recorded(&probe_pg, conninfo, t0p, src, nsrc, check, recorded);
            if (probe_rc == 0) {
                for (int i = 0; i < nsrc; i++) if (recorded[i]) need[i] = 0;
            }
        }
        free(check);
        if (probe_rc != 0) {
            const char *probe_err = "cannot query recorded prerequisites on substrate database";
            if (camp_pg) {
                camp_upsert(camp_pg, camp_id, camp_label, camp_trace, camp_host, camp_pid,
                            "failed", "failed", 0, 0, 0, probe_err);
                camp_event(camp_pg, camp_id, "error", "orchestrating", "failed", NULL, probe_err);
                PQfinish(camp_pg);
            }
            if (probe_pg) PQfinish(probe_pg);
            free(recorded); free(need);
            return 1;
        }
    } else if (want) for (int i = 0; i < nsrc; i++) need[i] = want[i] != 0;
    { int unset = 0;                                                        /* where a source is kept is the environment's to say: nothing begins until it says it */
      for (int i = 0; i < nsrc; i++) if (need[i] && src[i].unset[0]) { fprintf(stderr, "source %s: its root names $%s, which the environment does not set (Laplace-Operations laplace.env)\n", src[i].name, src[i].unset); unset++; }
      if (unset) { if (probe_pg) PQfinish(probe_pg); free(recorded); free(need); return 2; } }
    int *wentin = calloc((size_t)nsrc, sizeof(int));                       /* 1: it went in in this run, or has nothing to go in */
    int camp_total = 0, camp_done = 0;
    for (int i = 0; i < nsrc; i++) if (!want || want[i]) camp_total++;
    if (camp_pg) {
        PGconn *sub = ingest_pg_try(&probe_pg, conninfo);
        if (sub) {
            char gerr[256] = "";
            PGresult *gr = db_call_try(sub, LP_SQL_INGEST_GENERATION, NULL, gerr, sizeof gerr);
            if (gr && PQntuples(gr) == 1 && !PQgetisnull(gr, 0, 0)) {
                Args ga = {0}; arg_text(&ga, col_str(gr, 0, 0));
                PGresult *sr = db_call_try(camp_pg, LP_SQL_INGEST_CAMPAIGN_GEN, &ga, gerr, sizeof gerr);
                args_free(&ga); PQclear(sr);
            }
            PQclear(gr);
        }
        camp_upsert(camp_pg, camp_id, camp_label, camp_trace, camp_host, camp_pid,
                    "running", "orchestrating", 0, camp_total, 0, NULL);
        char start_msg[256];
        snprintf(start_msg, sizeof start_msg, "Started %s campaign (%d candidate sources)", camp_label, camp_total);
        camp_event(camp_pg, camp_id, "info", "orchestrating", "campaign-start", NULL, start_msg);
#ifdef _WIN32
        _putenv_s("LAPLACE_INGEST_PARENT_RUN_ID", camp_id);
        _putenv_s("LAPLACE_INGEST_RUN_ID", "");
#else
        setenv("LAPLACE_INGEST_PARENT_RUN_ID", camp_id, 1);
        unsetenv("LAPLACE_INGEST_RUN_ID");
#endif
    }
    const char *mode = plans ? "plan" : loads ? "load" : "inspect";
    const char *success = plans ? "planned" : loads ? "completed" : "inspected";
    printf("laplace ingest   %s   %s, in order\n\n", mode, want ? "the sources named" : "every source");
    printf("%-4s %-38s %-10s %10s   %s\n", "", "source", "", "seconds", "");
    double T = now(); int failed = 0, absent = 0, held = 0, empty = 0, went = 0, opt_in_skipped = 0;
    for (int i = 0; i < nsrc && !failed; i++) {
        if (want && !want[i]) continue;
        if (!want && src[i].opt_in && !allow_opt_in) {
            printf("%-4d %-38s %-10s %10s   opt-in source; name explicitly or pass --allow-opt-in\n", i + 1, src[i].name, "opt-in", "");
            camp_event(camp_pg, camp_id, "info", "orchestrating", "source-skipped", src[i].name, "opt-in source skipped");
            camp_done++;
            opt_in_skipped++;
            continue;
        }
        if (!need[i]) {
            const char *why = want
                ? (recorded[i] ? "what the sources named come after: in already, its files not read"
                               : "only what is in already comes after it: not read")
                : "in already, its files not read";
            printf("%-4d %-38s %-10s %10s   %s\n", i + 1, src[i].name, "recorded", "", why);
            camp_event(camp_pg, camp_id, "info", "orchestrating", "source-skipped", src[i].name, why);
            camp_done++;
            wentin[i] = 1;
            continue;
        }
        { const char *b = NULL;                                             /* recipes/order: what it comes after went in first, in this run */
          for (int a = 0; a < src[i].nafter && !b; a++) for (int j = 0; j < i; j++) if (!strcmp(src[j].name, src[i].after[a]) && wentin[j] != 1) b = src[j].name;
          if (b) { printf("%-4d %-38s %-10s %10s   it comes after %s, which did not go in\n", i + 1, src[i].name, "not begun", "", b);
                   camp_event(camp_pg, camp_id, "warning", "orchestrating", "source-skipped", src[i].name, "blocked by prerequisite");
                   short_of_order++; continue; } }
        int mine = 0; for (int k = 0; k < nrec; k++) mine += rec[k].source == i; mine += src[i].nreads;
        if (!mine) { printf("%-4d %-38s %-10s %10s   no recipe reads it yet\n", i + 1, src[i].name, "passed", ""); empty++; camp_done++; wentin[i] = 1; continue; }
        if (!src[i].found[0]) { printf("%-4d %-38s %-10s %10s   it is at none of its roots%s%s\n", i + 1, src[i].name, src[i].held[0] ? "held" : "absent", "", src[i].held[0] ? ": " : "", src[i].held);
            camp_event(camp_pg, camp_id, "info", "orchestrating", "source-skipped", src[i].name, src[i].held[0] ? "held" : "absent on disk");
            camp_done++;
            if (src[i].held[0]) held++; else absent++; continue; }
        double bytes_in = (double)source_bytes(&src[i], rec, nrec), before = loads ? db_bytes(&probe_pg, conninfo) : -1;
        if (bytes_in <= 0) { printf("%-4d %-38s %-10s %10s   its root holds no files%s%s\n", i + 1, src[i].name, src[i].held[0] ? "held" : "absent", "", src[i].held[0] ? ": " : "", src[i].held);
            camp_event(camp_pg, camp_id, "info", "orchestrating", "source-skipped", src[i].name, "root holds no files");
            camp_done++;
            if (src[i].held[0]) held++; else absent++; continue; }
        if (loads) { double whole = 0, have = room_left(&probe_pg, conninfo, &whole);
            if (have >= 0 && have < whole / 10) { char why[128]; snprintf(why, sizeof why, "no room: %.0f GB is left of %.0f GB", have, whole);
                printf("%-4d %-38s %-10s %10s   %s\n", i + 1, src[i].name, "not begun", "", why);
                camp_event(camp_pg, camp_id, "warning", "orchestrating", "source-skipped", src[i].name, why);
                short_of_room++; continue; } }
        fprintf(stderr, "laplace ingest   %s   %s\n", mode, src[i].name); fflush(stderr);
        camp_upsert(camp_pg, camp_id, camp_label, camp_trace, camp_host, camp_pid,
                    "running", src[i].name, camp_done, camp_total, (int64_t)((now() - T) * 1000.0), NULL);
        camp_event(camp_pg, camp_id, "info", "orchestrating", "source-queued", src[i].name, "starting source ingest");
        double t = now();
        int code;
        { char **av = malloc(sizeof(char *) * (size_t)(argc + 3)); int n = 0; av[n++] = self; av[n++] = "ingest";
          for (int a = 1; a < argc; a++) {
              if (!strcmp(argv[a], "--category")) { a++; continue; }
              if (!strcmp(argv[a], "--foundation") || !strcmp(argv[a], "--allow-opt-in")) continue;
              av[n++] = argv[a];
          }
          av[n++] = (char *)src[i].name; av[n] = NULL;
          code = os_run_logged(self, av, NULL, "LAPLACE_INGEST_ONE", "1"); free(av);
          if (code < 0) { fprintf(stderr, "%s: cannot start %s: %s\n", self, src[i].name, strerror(errno)); failed = 1; break; } }
        printf("%-4d %-38s %-10s %'10.1f\n", i + 1, src[i].name, code ? "FAILED" : success, now() - t);
        if (src[i].nfound > 1) printf("%-4s %-38s %-10s %10s   its root matches %d directories: it takes the last by name, %s\n", "", "", "", "", src[i].nfound, src[i].found);
        fflush(stdout);
        if (code) {
            failed = 1; fprintf(stderr, "%s: %s failed (exit %d)\n", src[i].name, mode, code);
            char fail_msg[256];
            snprintf(fail_msg, sizeof fail_msg, "%s: %s failed (exit %d)", src[i].name, mode, code);
            camp_fail_children(camp_pg, camp_id, fail_msg);
            camp_event(camp_pg, camp_id, "error", "orchestrating", "failed", src[i].name, fail_msg);
        } else {
            went++; camp_done++; wentin[i] = 1;
            camp_event(camp_pg, camp_id, "info", "orchestrating", "complete", src[i].name, "source ingest completed");
        }
        camp_upsert(camp_pg, camp_id, camp_label, camp_trace, camp_host, camp_pid,
                    "running", src[i].name, camp_done, camp_total, (int64_t)((now() - T) * 1000.0), NULL);
        if (!code && loads && before >= 0 && bytes_in > 0) { double after = db_bytes(&probe_pg, conninfo); if (after > before) room_keep(roomf, src[i].name, (after - before) / bytes_in); }     /* what it took, for the next run's check */
    }
    if (camp_pg) {
        int camp_err = failed || short_of_order || short_of_room;
        char summary[256];
        snprintf(summary, sizeof summary, "%d sources %s, %d absent, %d held, %d opt-in skipped, %d blocked",
                 went, success, absent, held, opt_in_skipped, short_of_order + short_of_room);
        camp_event(camp_pg, camp_id, camp_err ? "error" : "info", "complete",
                   camp_err ? "failed" : "complete", NULL, summary);
        camp_upsert(camp_pg, camp_id, camp_label, camp_trace, camp_host, camp_pid,
                    camp_err ? "failed" : "completed", camp_err ? "failed" : "complete",
                    camp_done, camp_total, (int64_t)((now() - T) * 1000.0), camp_err ? summary : NULL);
        PQfinish(camp_pg);
        camp_pg = NULL;
    }
    if (probe_pg) { PQfinish(probe_pg); probe_pg = NULL; }
    printf("\n%d sources %s, %d absent, %d held, %d opt-in skipped, %d without a recipe, %d short of space, %d blocked by prerequisites%s   %'.1f s\n",
           went, success, absent, held, opt_in_skipped, empty, short_of_room, short_of_order, failed ? ", one failed" : "", now() - T);
    /* each source that went in merged its own stage as it ended (cmd_ingest); one that failed left its stage, and its
     * next run takes up from it (what is staged is looked for as what is recorded is) */
    /* a plan is the check that every source is where its recipe says (Laplace-Engine#60): one that is not fails it */
    free(wentin); free(recorded); free(need); return failed || short_of_order || short_of_room || (plans && absent);
}
