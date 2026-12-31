#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* laplace ingest: files through their recipes.
 *   laplace ingest [-d conninfo] [-t tier0.bin] [-r recipes/] [-j threads] [-s source] [--whole] [--no-load] [--plan] file...
 *   laplace ingest [options]          with nothing named: every source, in the order they go in
 * Files decompose on every core; each is recomposed from the node table and compared with its bytes. A file is a
 * trunk in the DAG, over its metadata and its content (file.c); a file whose trunk is recorded already is recorded,
 * and nothing of it is written again. Then new nodes are written, and what was attested is played and recorded. Live counters go to stderr, phase times to stdout. */
#include "ingest_internal.h"
#include "recipe_pair.h"
#include "zip_input.h"
#include "chess_cache.h"
#include "math_cache.h"
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/statvfs.h>
#include "ingest_progress.h"

static int cli_trunks_flag = 0;
/* A read team owns the active node table. A publisher may own the previous
 * table until load_finish joins it. Fold materialized roots and events
 * before crossing that boundary. */
PGconn *ingest_pg_ensure(PGconn **slot, const char *conninfo){
    if (*slot && PQstatus(*slot) == CONNECTION_OK) return *slot;
    if (*slot) { PQfinish(*slot); *slot = NULL; }
    *slot = db_connect(conninfo);
    return *slot;
}
PGconn *ingest_pg_try(PGconn **slot, const char *conninfo){
    if (*slot && PQstatus(*slot) == CONNECTION_OK) return *slot;
    if (*slot) { PQfinish(*slot); *slot = NULL; }
    *slot = db_try(conninfo);
    return *slot;
}
typedef struct {
    const char *conninfo; int threads; Fold *fold; LoadStats *stats;
    uint64_t budget, flushes, input_bytes, input_limit;
    int defer_flush;
    Ref *roots; size_t nroots, croots;
    Events events;
    File **complete; size_t ncomplete, ccomplete;
    File **submitted; size_t nsubmitted;
} StreamWindow;
static void finish_window(StreamWindow *window){
    load_finish(window->stats);
    for(size_t i=0;i<window->nsubmitted;i++)progress_file("file-composed",window->submitted[i]);
    free(window->submitted);window->submitted=NULL;window->nsubmitted=0;
}
static void submit_files(StreamWindow *window,File *files,File *const *pointers,size_t count){
    if(!count)return;
    window->submitted=xrealloc(NULL,count*sizeof *window->submitted);
    for(size_t i=0;i<count;i++)window->submitted[i]=pointers?pointers[i]:files+i;
    window->nsubmitted=count;
}
static int stream_window_flush(StreamWindow *window){
    if (!window->nroots && !window->events.n && !window->ncomplete) return 0;
    File batch = {.said=window->roots, .nsaid=window->nroots, .ev=window->events};
    finish_window(window);
    if (load_window(window->conninfo, window->threads, &batch, 1, window->complete, window->ncomplete, window->stats, 1)) return 1;
    /* Report completion only when the publisher has committed the closure. */
    submit_files(window,NULL,window->complete,window->ncomplete);
    window->nroots=window->events.n=window->ncomplete=0;
    window->input_bytes=0;
    uint64_t buffered=window->croots*sizeof *window->roots + window->events.cap*sizeof *window->events.e
        + window->ccomplete*sizeof *window->complete;
    if (buffered >= window->budget) {
        free(window->roots); free(window->events.e); free(window->complete);
        window->roots=NULL; window->croots=0; window->events=(Events){0}; window->complete=NULL; window->ccomplete=0;
    }
    window->flushes++;
    if (!progress_console()) progress_log_window(window->flushes);
    return 0;
}
static void stream_window_root(StreamWindow *window, const Ref *root){
    static const lp_id absent={{0}};
    if (lp_id_eq(&root->id,&absent)) return;
    table_annotate_roots(root, 1);
    if (window->nroots == window->croots) {
        window->croots = window->croots ? window->croots * 2 : 1;
        window->roots = xrealloc(window->roots, window->croots * sizeof *window->roots);
    }
    window->roots[window->nroots++] = *root;
}
static int stream_window_over_budget(const StreamWindow *window){
    uint64_t resident = table_resident_bytes() + window->croots * sizeof *window->roots
        + window->events.cap * sizeof *window->events.e + window->ccomplete * sizeof *window->complete;
    return window->ncomplete ||
        resident >= window->budget || window->input_bytes >= window->input_limit;
}
static int stream_window_add(StreamWindow *window, File *file){
    if (file->known || file->skipped) return 0;
    progress_track_file(file);
    fold_events(window->fold, file, 1);
    for (uint64_t i=0; i<file->ev.n; i++) ev_push(&window->events, &file->ev.e[i]);
    if (file->has_file) stream_window_root(window, &file->file);
    else {
        stream_window_root(window, &file->trunk);
        for (uint64_t i=0; i<file->nsaid; i++) stream_window_root(window, &file->said[i]);
    }
    if (file->has_lineage) stream_window_root(window, &file->lineage);
    if (!file->partial && !file->incomplete && !file->invalid) {
        if (window->ncomplete == window->ccomplete) {
            window->ccomplete = window->ccomplete ? window->ccomplete * 2 : 1;
            window->complete = xrealloc(window->complete, window->ccomplete * sizeof *window->complete);
        }
        window->complete[window->ncomplete++] = file;
    }
    if (window->defer_flush) return 0;
    return stream_window_over_budget(window) ? stream_window_flush(window) : 0;
}
typedef struct {
    const char *conninfo; int threads, show, loading; File *file; Fold *fold; LoadStats *stats;
    uint64_t *events, accounted; double database_seconds, *source_seconds; StreamWindow *window;
} StreamLoad;
static int stream_record_batch(void *context, const Ref *things, size_t n, const Ref *metadata, size_t nm, const Events *events){
    StreamLoad *stream = context; File *file = stream->file;
    size_t roots = 0; const Ref *root = NULL;
    if (file->assembly) {
        file_stream_add(file, things, n, metadata, nm, events->n);
        root = file_stream_roots(file, &roots);
    }
    Events previous = file->ev; Ref *said = file->said; uint64_t nsaid = file->nsaid, csaid = file->csaid;
    file->ev = *events; file->said = (Ref *)root; file->nsaid = roots; file->csaid = roots;
    /* Claim events cannot describe records which state no claims. Inspect the
     * actual product roots before this streaming window releases its DAG. */
    if (stream->show && tsv_claims) for (size_t i=0; i<n; i++) tsv_record(&things[i].id,0);
    if (stream->show) show_record_events(file);
    *stream->events += events->n;
    double begin = now(); int result = 0;
    if (stream->loading) {
        /* Count decoded bytes once, even if several callbacks share a read.
         * A short grammar frame does not require its own transaction. */
        if (file->bytes > stream->accounted) {
            stream->window->input_bytes += file->bytes - stream->accounted;
            stream->accounted = file->bytes;
        }
        result = stream_window_add(stream->window, file);
    }
    double elapsed = now() - begin; stream->database_seconds += elapsed;
    if (stream->source_seconds) *stream->source_seconds += elapsed;
    file->ev = previous; file->said = said; file->nsaid = nsaid; file->csaid = csaid;
    if (!result) {
        if (!stream->loading) table_reset();
        progress_file("progress", file);
        const char *name=strrchr(file->path,'/');name=name?name+1:file->path;
        if (progress_console() && stream->loading) fprintf(stderr, "\r  %s: %'llu records read; %'llu new entities, %'llu new paths committed   ",
                name,(unsigned long long)file->records,(unsigned long long)stream->stats->ent_rows,(unsigned long long)stream->stats->phy_rows);
        else if(progress_console()) fprintf(stderr, "\r  %s: %'llu records inspected   ",name,(unsigned long long)file->records);
    }
    return result;
}
typedef struct {
    const char *conninfo; int threads, show, loading; Fold *fold; LoadStats *stats;
    uint64_t *events; double database_seconds; StreamWindow *window;
    const File *rejected;
    uint64_t incomplete;
} SourceCompletion;
static int source_file_ready(void *context, File *file){
    SourceCompletion *source = context; double start = now();
    if (!file->partial) file_close(file);
    /* The initial read checks each input once. Only a deferred completion
     * can change its status later, including during the final drain. */
    /* Match the immediate path: inspect completed claims even when a
     * different reference in this file failed. Streaming callbacks already
     * showed their own batches. Rejection below still precedes staging. */
    if (source->show && !file->emit) show_record_events(file);
    if (!file->partial && (file->invalid || file->incomplete)) {
        if (!source->rejected) source->rejected = file;
        source->incomplete += file->incomplete;
        return 0;
    }
    int streamed = file->emit != NULL;
    if (file->emit) {
        Events empty = {0};
        if (file->emit(file->emit_context, NULL, 0, NULL, 0, &empty)) return 1;
        file->emit = NULL; file->emit_context = NULL;
    } else {
        *source->events += file->ev.n;
        if (source->loading) {
            if (stream_window_add(source->window, file)) return 1;
        }
    }
    if (source->loading && !streamed) source->database_seconds += now() - start;
    if (!source->loading) progress_file("file-composed", file);
    if (!file->partial && (cli_trunks_flag || os_config()->trunks)) { char id[33]; id_text(&file->trunk.id, id); fprintf(stderr, "  trunk %s  %s\n", id, file->path); }
    return 0;
}
typedef struct {
    uint64_t bytes;
    int readers, loading, preview, show, parallel_files, independent;
} InputFlow;

static int stream_input(const InputFlow *flow, const File *file, uint64_t bytes){
    if (file->known || file->skipped || !recipe_record_streamable(file->recipe)) return 0;
    if (!flow->loading && !flow->preview) return 0;
    if (flow->preview && flow->show) return 1;
    /* Compressed byte counts cannot bound the number of decoded records. */
    size_t n = strlen(file->path);
    return !flow->parallel_files || file->recipe->native || file->recipe->decoder ||
        file->zip || (n > 3 && !strcmp(file->path + n - 3, ".gz")) || bytes > flow->bytes;
}

static int independent_file(const File *file){
    const Recipe *r=file->recipe;
    PairBinding pair={0};
    return !say_has_keys(r) && !say_reads_source_keys(r) && !say_refers(r,0) &&
           !lp_say_pair_binding(r,file->path,&pair);
}

/* An independent reader can take the next file as soon as it hands off
 * its arena. Keep the aggregate byte bound and every dependency fence.
 * Shared tables still admit at most one active file per reader. */
static int read_team_end(const InputFlow *flow, const File *files, const size_t *depth,
                         const uint64_t *sizes, int begin, int count, uint64_t *bytes,int *readers){
    int end = begin, active = 0;
    int independent=flow->independent && !say_source_has_pending() && !table_end();
    while (end < count && depth[end] == depth[begin]) {
        const File *file = &files[end];
        if (!file->known && !file->skipped) {
            if (stream_input(flow,file,sizes[end])) break;
            if (active && (*bytes >= flow->bytes || sizes[end] > flow->bytes - *bytes)) break;
            if(independent && !independent_file(file)){
                if(active)break;
                independent=0;
            }
            if(!independent && active==flow->readers)break;
            *bytes += sizes[end];
            active++;
        }
        end++;
    }
    *readers=independent && active>1 ? (active<flow->readers?active:flow->readers) : 0;
    return end;
}

typedef struct { uint64_t submitted, early, refills; int peak; } FileFlow;
static int read_independent(StreamWindow *window,File *files,const uint64_t *sizes,
                            int first,int end,int readers,FileFlow *flow,double *elapsed,uint64_t *events){
    finish_window(window);
    table_readers_open((unsigned)window->threads);
    FileLoaders *team=file_loaders_begin(readers);
    int active=0, failed=0;
    double since=0;
    pthread_mutex_t publication=PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_t timing=PTHREAD_MUTEX_INITIALIZER;
    int used=0;
    #pragma omp parallel for num_threads(readers) firstprivate(used) schedule(dynamic,1)
    for(int i=first;i<end;i++){
        File *file=files+i;
        if(file->known || file->skipped)continue;
        pthread_mutex_lock(&publication);
        int stop=failed;
        if(!stop)progress_file("file-start",file);
        pthread_mutex_unlock(&publication);
        if(stop)continue;
        /* Account for the union of reader intervals. Publication wait
         * between successive inputs on one lane is not decomposing. */
        pthread_mutex_lock(&timing);
        if(!active++)since=now();
        if(active>flow->peak)flow->peak=active;
        if(used++)flow->refills++;
        pthread_mutex_unlock(&timing);
        int lane=omp_get_thread_num();
        table_reader_begin((unsigned)lane,sizes[i]);
        decompose_file(CTX[lane],file);
        if(file->partial)file_read_failed(file,"independent file retained a source dependency");
        if(!file->read_error && file->exact>0)file_close(file);
        int valid=!file->read_error && file->exact>0 && !file->incomplete && !file->invalid;
        if(valid)table_kinds();
        pthread_mutex_lock(&timing);
        if(!--active)*elapsed+=now()-since;
        pthread_mutex_unlock(&timing);
        LoadStats delta={0};
        int status=valid?load_reader_file(team,file,&delta):0;
        /* Publish progress after commit. No database wait while holding
         * the journal mutex, and no recycling another worker's arena. */
        pthread_mutex_lock(&publication);
        if(status)failed=1;
        else if(valid){
            load_collect_file(window->stats,&delta);
            progress_file("file-composed",file);
            flow->submitted++;
            pthread_mutex_lock(&timing);
            if(active)flow->early++;
            pthread_mutex_unlock(&timing);
            *events+=file->ev.n;
            free(file->ev.e);file->ev=(Events){0};
        }
        pthread_mutex_unlock(&publication);
        table_reader_end();
    }
    file_loaders_end(team,window->stats);
    pthread_mutex_destroy(&timing);
    pthread_mutex_destroy(&publication);
    return failed;
}

static const uint64_t *by_size_of;                                    /* the batch's files, longest first, ties in the order given */
static int by_size(const void *a, const void *b){ int i = *(const int *)a, j = *(const int *)b; uint64_t x = by_size_of[i], y = by_size_of[j]; return x < y ? 1 : x > y ? -1 : i - j; }
static size_t file_dependency(const File *file){return lp_say_file_dependency(file->recipe,file->path);}
static int file_reading_order(const void *a,const void *b){
    const File *x=a,*y=b;
    size_t xl=x->recipe?x->recipe->dependency_level:0, yl=y->recipe?y->recipe->dependency_level:0;
    if(xl!=yl)return xl<yl?-1:1;
    PairBinding px={0}, py={0};
    int hx=lp_say_pair_binding(x->recipe,x->path,&px), hy=lp_say_pair_binding(y->recipe,y->path,&py);
    if(hx && hy){
        /* Keep each pair's lead immediately followed by its own partner so
         * pair-scoped keys can be evicted via keys_reset_pair() once the pair
         * closes instead of retaining all pairs simultaneously in RAM. */
        int pc=strcmp(px.pair,py.pair);
        if(pc)return pc<0?-1:1;
        if(px.role!=py.role)return px.role<py.role?-1:1;
    } else {
        size_t xd=file_dependency(x), yd=file_dependency(y);
        if(xd!=yd)return xd<yd?-1:1;
    }
    if(x->trust!=y->trust)return x->trust>y->trust?-1:1;
    return x->order<y->order?-1:x->order>y->order;
}
static lp_id witness_trunk, witness_lineage; static double witness_trust; static int has_witness_trunk, has_witness_lineage, witness_supersedes;   /* the source's trunk, the witness: its trust and lineage keyed by it */
/* ---- laplace witness: what a witness named at run time states (feedback on an answer, an attested fact, an outcome, a
 * measured cost), recorded as a source is. The witness is no directory of recipes: its name, its trust class and its
 * lineage are given, and the files are what it states, each read by the recipe any file of its kind is read by (a
 * .statement by recipes/statement.recipe: a claim a line). Everything else is cmd_ingest, unchanged: the files
 * decompose through the record VM, the trunk is [the witness's name, its files' trunks in path order], and that trunk is
 * the witness its attestations are keyed by, at its class's prior. A file's pathname is from the directory its files
 * share, or from --root DIR, which every file is under: an application that keeps what a witness states at its own
 * relative paths (an upload's folders) has those paths recorded as the files' pathnames. */
typedef struct { const char *as, *class_label, *lineage; char root[4096]; } RuntimeWitness;
static const RuntimeWitness *runtime_witness;
int cmd_witness(int argc, char **argv){
    const char *conninfo = NULL, *t0p = NULL, *rdir = NULL, *threads = NULL, *root = NULL; int no_load = 0, claims = 0;
    RuntimeWitness w = {0};
    int a = opts(argc, argv, (const Opt[]){ { .flag = "-d", .kind = 's', .at = &conninfo }, { .flag = "-t", .kind = 's', .at = &t0p }, { .flag = "-r", .kind = 's', .at = &rdir }, { .flag = "-j", .kind = 's', .at = &threads },
        { .flag = "--as", .kind = 's', .at = &w.as }, { .flag = "--class", .kind = 's', .at = &w.class_label }, { .flag = "--lineage", .kind = 's', .at = &w.lineage },
        { .flag = "--root", .kind = 's', .at = &root },
        { .flag = "--no-load", .kind = 'b', .at = &no_load }, { .flag = "--claims", .kind = 'b', .at = &claims }, { 0 } });
    if (a >= argc || argv[a][0] == '-' || !w.as || !*w.as || !w.class_label || !*w.class_label) {
        fputs("usage: laplace witness [-d conninfo] [-t tier0.bin] [-r recipes] [-j threads] --as WITNESS --class CLASS [--lineage NAME] [--root DIR] [--no-load] [--claims] file...\n", stderr); return 2; }
    if (root) {                                                               /* the directory the files' pathnames are from, as the OS resolves it */
        struct stat st; char real[4096];
        if (!realpath(root, real) || stat(real, &st) || !S_ISDIR(st.st_mode) || strlen(real) >= sizeof w.root) { fprintf(stderr, "witness: --root %s is not a directory\n", root); return 2; }
        for (char *q = real; *q; q++) if (*q == '\\') *q = '/';
        size_t k = strlen(real); while (k > 1 && real[k - 1] == '/') real[--k] = 0;
        memcpy(w.root, real, k + 1);
    }
    if (strlen(w.as) >= sizeof ((Source *)0)->witness || strchr(w.as, '{') || strchr(w.as, '\n') || (w.lineage && (strlen(w.lineage) >= sizeof ((Source *)0)->lineage || strchr(w.lineage, '\n')))) {
        fputs("witness: a witness and a lineage are names of at most 127 bytes on one line, a witness without {\n", stderr); return 2; }
    if (!w.lineage) w.lineage = w.as;                                          /* what one witness states at different times is one lineage: its repeats are no independent consensus */
    /* The files as the OS resolves them, and the directory they share: a file's pathname is from there, never the host's. */
    char **av = calloc((size_t)argc + 12, sizeof *av); int n = 0; if (!av) { perror("witness"); return 1; }
    av[n++] = "ingest";
    if (conninfo) { av[n++] = "-d"; av[n++] = (char *)conninfo; }
    if (t0p) { av[n++] = "-t"; av[n++] = (char *)t0p; }
    if (rdir) { av[n++] = "-r"; av[n++] = (char *)rdir; }
    if (threads) { av[n++] = "-j"; av[n++] = (char *)threads; }
    if (no_load) av[n++] = "--no-load";
    if (claims) av[n++] = "--claims";
    for (int i = a; i < argc; i++) {
        struct stat st; char *real = malloc(4096);
        if (!real || !realpath(argv[i], real) || stat(real, &st) || !S_ISREG(st.st_mode)) { fprintf(stderr, "witness: %s is not a file\n", argv[i]); return 2; }
        for (char *q = real; *q; q++) if (*q == '\\') *q = '/';
        if (root) {                                                           /* a file is under the root it is named from, or it is refused */
            size_t rl = strlen(w.root);
            if (strncmp(real, w.root, rl) || real[rl] != '/') { fprintf(stderr, "witness: %s is not under --root %s\n", argv[i], w.root); return 2; }
            av[n++] = real; continue;
        }
        char *slash = strrchr(real, '/'); size_t dir = slash ? (size_t)(slash - real) : 0;
        if (i == a) { memcpy(w.root, real, dir); w.root[dir] = 0; }
        else { size_t k = 0; while (w.root[k] && k < dir && w.root[k] == real[k]) k++;
               if (w.root[k] || (real[k] != '/' && k != dir)) { while (k && w.root[k - 1] != '/') k--; if (k) k--; }
               w.root[k] = 0; }
        av[n++] = real;
    }
    runtime_witness = &w; int rc = cmd_ingest(n, av); runtime_witness = NULL;
    return rc;
}
static const char *ingesting;
const char *ingest_database(void){ return ingesting ? ingesting : laplace_db(); }
/* All writers have joined before the source reaches this exit. A rejected
 * reading can still have committed structural windows in the shared indexes. */
static void ingest_failed(LoadStats *stats, const lp_id *source_id, const char *error){
    load_reject(stats);
    progress_end("failed",source_id,error);
}
static void report_quarantine_summary(File *files, int nfiles){
    for (int i = 0; i < nfiles; i++) {
        if (!files[i].partial && !files[i].known && !files[i].skipped && !files[i].incomplete && !files[i].invalid) {
            uint64_t qn = files[i].quarantined + files[i].quarantined_unknown;
            if (qn) {
                double ppm = files[i].records ? ((double)qn * 1e6 / (double)files[i].records) : 0.0;
                char qmsg[320];
                if (files[i].quarantined_unknown_keys) {
                    snprintf(qmsg, sizeof qmsg, "quarantined %llu/%llu records (%llu unknown keys, %.1f ppm <= %u ppm limit)",
                        (unsigned long long)qn, (unsigned long long)files[i].records,
                        (unsigned long long)files[i].quarantined_unknown_keys, ppm,
                        files[i].source ? files[i].source->quarantine_ppm : 0u);
                } else {
                    snprintf(qmsg, sizeof qmsg, "quarantined %llu/%llu records (%.1f ppm <= %u ppm limit)",
                        (unsigned long long)qn, (unsigned long long)files[i].records, ppm,
                        files[i].source ? files[i].source->quarantine_ppm : 0u);
                }
                fprintf(stderr, "  %s: %s\n", files[i].path, qmsg);
                progress_write_msg("quarantine-summary", &files[i], NULL, NULL, qmsg);
            }
        }
    }
}

static uint64_t total_quarantined_records(const File *files, int nfiles){
    uint64_t total_q = 0;
    for (int i = 0; i < nfiles; i++) total_q += files[i].quarantined + files[i].quarantined_unknown;
    return total_q;
}

int cmd_ingest(int argc, char **argv){
    const char *conninfo = laplace_db(), *t0p = NULL, *rdir = laplace_recipes();
    int highway = 0, threads = 0, do_load = 1, show_claims = 0, entities = 0, catalog = 0, list = 0, list_categories = 0;
    int foundation = 0, allow_opt_in = 0, cli_no_journal = 0;
    int cli_trunks = 0, cli_one = 0; long long cli_batch_mb = 0;
    const char *cli_run_id = NULL, *cli_progress = NULL, *category = NULL;
    const char *default_conninfo = conninfo;
    const char *of = NULL; extern int load_whole;
    int a = opts(argc, argv, (const Opt[]){ { .flag = "-d", .kind = 's', .at = &conninfo }, { .flag = "-t", .kind = 's', .at = &t0p }, { .flag = "-r", .kind = 's', .at = &rdir }, { .flag = "-j", .kind = 'i', .at = &threads },
        { .flag = "-s", .kind = 's', .at = &of },                                                       /* the files named are this source's: a part of it at a time */
        { .flag = "--highway", .kind = 'b', .at = &highway },
        { .flag = "--catalog", .kind = 'b', .at = &catalog },
        { .flag = "--list-sources", .kind = 'b', .at = &list },
        { .flag = "--list-categories", .kind = 'b', .at = &list_categories },
        { .flag = "--category", .kind = 's', .at = &category },
        { .flag = "--foundation", .kind = 'b', .at = &foundation },
        { .flag = "--allow-opt-in", .kind = 'b', .at = &allow_opt_in },
        { .flag = "--whole", .kind = 'b', .at = &load_whole },                                          /* after a run that was cut off: every node is looked for */
        { .flag = "--no-load", .kind = 'v', .at = &do_load, .val = 0 }, { .flag = "--plan", .kind = 'v', .at = &do_load, .val = -1 },
        { .flag = "--claims", .kind = 'b', .at = &show_claims },                                        /* what the recipes attest, as text; nothing is loaded */
        { .flag = "--claims-tsv", .kind = 'b', .at = &tsv_claims },                                     /* --claims for a machine: a claim a line, its parts between tabs */
        { .flag = "--entities", .kind = 'b', .at = &entities },                                         /* what the recipes would record, entities and claims; nothing is loaded */
        { .flag = "--batch-mb", .kind = 'l', .at = &cli_batch_mb },
        { .flag = "--trunks", .kind = 'b', .at = &cli_trunks },
        { .flag = "--one", .kind = 'b', .at = &cli_one },
        { .flag = "--no-journal", .kind = 'b', .at = &cli_no_journal },
        { .flag = "--run-id", .kind = 's', .at = &cli_run_id },
        { .flag = "--progress", .kind = 's', .at = &cli_progress },
        { 0 } });
    ingest_progress_set_cli(cli_run_id, cli_progress, cli_no_journal);
    cli_trunks_flag = cli_trunks;
    ingesting = conninfo;
    if (catalog || list || list_categories) {
        if (a < argc || of || highway || show_claims || tsv_claims || entities || do_load != 1 || category || foundation || (catalog + list + list_categories > 1)) {
            fputs("Use ingest --catalog, --list-sources, or --list-categories with optional -r recipes.\n", stderr); return 2;
        }
        return list_categories ? recipes_categories(rdir, stdout) : recipes_catalog(rdir, stdout, catalog);
    }
    if (highway) {
        if (a < argc || of || category || foundation || show_claims || tsv_claims || entities || do_load < 0) { fprintf(stderr, "--highway admits only the existing highway contents; use -d, -t, -j or --no-load\n"); return 2; }
        return ingest_highway(conninfo, t0p, threads, do_load);
    }
    if (tsv_claims && entities) { fprintf(stderr, "--claims-tsv writes claims, not entities\n"); return 2; }
    /* An explicit no-load preview is entirely local. Plain --entities may
     * annotate the preview with database presence, but must not override it. */
    int asking = do_load > 0;
    if (entities || tsv_claims) show_claims = 1;
    if (show_claims) do_load = 0;
    if (a < argc && argv[a][0] == '-') { fprintf(stderr, "usage: laplace ingest [-d conninfo] [-t tier0.bin] [-r recipes] [-j threads] [--whole] [--no-load] [--plan] [--claims] [--claims-tsv] [--entities] [--foundation | --category CAT] [--allow-opt-in] source|file...\n       laplace ingest [--catalog | --list-sources | --list-categories] [-r recipes]\n"); return 2; }
    if ((category || foundation) && (a < argc || of || show_claims || (category && foundation))) {
        fprintf(stderr, "ingest: --foundation and --category select sources on their own (do not combine with each other, -s, --claims, or positional sources)\n"); return 2;
    }
    /* what a recipe would say is shown of files: of nothing named it is no ingest of every source, and --entities, which
     * asks the database of every composition, is of files only, never a source by its name */
    if (show_claims && a >= argc) { fprintf(stderr, "--claims and --entities show what files would record: name the files\n"); return 2; }
    Recipe *rec = NULL; int nrec = recipes_load(rdir, &rec), nsrc; Source *src = sources_loaded(&nsrc);
    if (runtime_witness) {                                                    /* the files named are the witness's, and no name among them is a source's */
        walking = source_runtime(runtime_witness->as, runtime_witness->class_label, runtime_witness->lineage, runtime_witness->root);
        src = sources_loaded(&nsrc); nsrc = 0;
    }
    if (entities) for (int i = a; i < argc; i++) { struct stat st_; if (stat(argv[i], &st_)) { fprintf(stderr, "--entities shows what files would record: %s is no file (a sample of a source: -s SOURCE FILE)\n", argv[i]); return 2; } }
    /* Validate the complete selection before a named source can open a load.
     * A misspelled source is not an empty, successfully ingested file. */
    for (int i=a; i<argc; i++) {
        int k=0; while(k<nsrc && !source_named(&src[k],argv[i])) k++;
        if(k<nsrc) continue;
        struct stat input;
        if(stat(argv[i],&input)) {
            fprintf(stderr,"ingest: %s is neither a declared source nor an accessible file or directory: %s\n",argv[i],strerror(errno));
            return 2;
        }
        if(!S_ISREG(input.st_mode) && !S_ISDIR(input.st_mode)) {
            fprintf(stderr,"ingest: %s is not a regular file or directory\n",argv[i]);
            return 2;
        }
    }
    for (int k = 0; k < nrec; k++) if (!strcmp(rec[k].name, "file")) file_record_stock(&rec[k]);   /* what the OS keeps of every file: the stock recipe file */
    if (of) {
        int k = 0; while (k < nsrc && !source_named(&src[k], of)) k++;
        if (k == nsrc) { fprintf(stderr, "%s is not a source\n", of); return 2; }
        walking = &src[k];
        /* The registered root is the complete source, whether an operator names
         * it or supplies that same directory to an installed client. Only a
         * genuine slice suppresses the corpus witness. Preserve explicit file
         * selection for claim inspection, which requires file input. */
        char selected[4096], declared[4096];
        if (!show_claims && a + 1 == argc && src[k].found[0]
            && realpath(argv[a], selected) && realpath(src[k].found, declared)
            && !strcmp(selected, declared)) {
            argv[a] = src[k].name; of = NULL; walking = NULL;
        }
    }
    if (category || foundation) {
        int *want = calloc((size_t)(nsrc ? nsrc : 1), sizeof(int));
        int selected = 0, matched_any = 0;
        if (foundation) {
            for (int k = 0; k < nsrc; k++) if (src[k].foundation && !src[k].opt_in) { want[k] = 1; selected++; matched_any++; }
        } else {
            char list_buf[512]; snprintf(list_buf, sizeof list_buf, "%s", category);
            char *save = NULL;
            for (char *slug = strtok_r(list_buf, ",", &save); slug; slug = strtok_r(NULL, ",", &save)) {
                if (!*slug) continue;
                int found_slug = 0;
                for (int k = 0; k < nsrc; k++) {
                    if (strcmp(src[k].category, slug)) continue;
                    found_slug = 1; matched_any++;
                    if (!src[k].opt_in || allow_opt_in) { want[k] = 1; selected++; }
                }
                if (!found_slug) {
                    fprintf(stderr, "ingest: unknown category %s (use --list-categories)\n", slug);
                    free(want); return 2;
                }
            }
        }
        if (!selected) {
            if (matched_any)
                fprintf(stderr, "ingest: category %s contains only opt-in/local sources; name a source explicitly or pass --allow-opt-in\n", category ? category : "foundation");
            else
                fprintf(stderr, "ingest: no sources matched selection\n");
            free(want); return 2;
        }
        for (int k = nsrc - 1; k >= 0; k--) if (want[k]) for (int x = 0; x < src[k].nafter; x++) for (int j = 0; j < k; j++) if (!strcmp(src[j].name, src[k].after[x]) && !want[j]) want[j] = 2;
        int rc = ingest_every(a, argv, src, nsrc, rec, nrec, want); free(want); return rc;
    }
    /* A bare declared source keeps its meaning when the current directory has
     * the same name. Explicit ./ or absolute paths still select file input. */
    { int named = 0; for (int i = a; i < argc; i++) { int k = 0; while (k < nsrc && !source_named(&src[k], argv[i])) k++; named += k < nsrc; }
      if (named && named == argc - a && !of && !cli_one && !os_config()->ingest_one) {   /* sources by name: each its own run, in recipes/order, after everything it comes after */
          int *want = calloc((size_t)nsrc, sizeof(int)); for (int i = a; i < argc; i++) for (int k = 0; k < nsrc; k++) if (source_named(&src[k], argv[i])) want[k] = 1;
          plan_dependencies(src,nsrc,want);
          int rc = ingest_every(a, argv, src, nsrc, rec, nrec, want); free(want); return rc; } }
    for (int i = a; i < argc; i++) {                                         /* a source by its name, or files and directories */
        struct stat st; int k = 0; while (k < nsrc && !source_named(&src[k], argv[i])) k++;
        if (k < nsrc) {
            if (src[k].unset[0]) { fprintf(stderr, "source %s: its root names $%s, which the environment does not set (Laplace-Operations laplace.env)\n", src[k].name, src[k].unset); return 2; }
            if (!src[k].found[0]) { fprintf(stderr, "source %s is not at any of its roots\n", src[k].name); return 1; }
            const Source *was = walking; walking = &src[k];
            source_walk(&src[k]);
            walking = was;
        }
        else {                                                               /* a file or directory: under a source's root, it is that source's */
            const Source *was = walking; char real[4096]; if (!walking && realpath(argv[i], real))
                for (int z = 0; z < nsrc; z++) { size_t l = strlen(src[z].found); if (l && !strncmp(real, src[z].found, l) && (real[l] == '/' || !real[l])) { walking = &src[z]; break; } }
            if (!stat(argv[i], &st) && S_ISDIR(st.st_mode)) walk_dir(argv[i]);
            else add_path(argv[i]);
            walking = was;
        }
    }
    if (a >= argc && !of) return ingest_every(argc, argv, src, nsrc, rec, nrec, NULL);         /* nothing named: every source, in order */
    int nfiles = npaths; if (nfiles <= 0) { fprintf(stderr, "no files\n"); return 2; }
    /* Validate every distinct source represented by this input set.
     * NULL is the direct-file case. Runtime witnesses need not be present
     * in the named catalog. */
    lp_strmap *checked = lp_strmap_sized(sizeof(char));
    int stop = 0;
    for (int i = 0; i < nfiles; i++) {
        bool fresh;
        lp_strmap_get(checked, &path_of[i], sizeof(path_of[i]), &fresh);
        if (fresh) stop += recipes_broken(rec, nrec, path_of[i]);
    }
    lp_strmap_free(checked);
    if (stop) return 2;
    if (do_load < 0) return report_inputs(stdout,0,rec,nrec);
    if (threads <= 0) threads = omp_get_max_threads();
    omp_set_num_threads(threads); omp_set_max_active_levels(1);
    setlocale(LC_NUMERIC, "en_US.UTF-8");
    double T = now(), t;

    tier0_open(t0p);
    table_init();
    printf("laplace ingest   %d threads   cpu: %s   dispatch: %s   %d recipes\n", threads, lp_cpu_describe(lp_cpu_features()), lp_cpu_describe(lp_cpu_active()), nrec);

    File *files = ingest_inputs(0, rec, nrec, &nfiles, 0);
    int uncovered = 0;
    for (int i=0;i<nfiles;i++) uncovered+=files[i].skipped && files[i].coverage==RECIPE_UNCOVERED;
    /* Providers first, then stated witness trust, then original declaration
     * order. One stable ordering replaces per-file recursive graph walks and
     * two quadratic insertion sorts. Cyclic recipe groups share a level. */
    lp_sort(files,(size_t)nfiles,sizeof *files,file_reading_order);
    size_t *depth=calloc((size_t)nfiles,sizeof *depth);
    for(int i=0;i<nfiles;i++)depth[i]=file_dependency(files+i);
    for (int i = 0; i < nfiles; i++) files[i].order = (uint32_t)i;              /* the order a key defined in two files is kept by */
    report_coverage(stdout,files,nfiles,uncovered);
    /* Every file is read: a file is known by its trunk, which is content alone, so an unchanged file is found only once it is
     * decomposed, and pruned there trunk to leaf with everything beneath it. */
    fflush(stdout); /* Keep catalog/coverage output before any worker's failure in redirected logs. */
    ctx_open(threads);

    /* ---- a batch at a time: decomposed on every core, recomposed and compared, recorded, and the table emptied for
     * the next. A file too long for one batch is read a stretch at a time, if its records can be parted. */
    t = now();
    uint64_t batch_mb = cli_batch_mb > 0 ? (uint64_t)cli_batch_mb : (os_config()->batch_mb ? os_config()->batch_mb : 1024u);
    uint64_t batch = batch_mb << 20;
    uint64_t bytes = 0, nev = 0; int done = 0, exact = 0, mism = 0, batches = 0; double t_dec = 0, t_rec = 0; LoadStats st = { 0 };
    Fold *fold = fold_new();                                                  /* cumulative evidence, updated in PostgreSQL as each batch flows */
    uint64_t working_bytes = os_config()->working_set_bytes ? os_config()->working_set_bytes : batch;
    if (!(os_config()->explicit_config && os_config()->working_set_bytes > 0)) {
        const char *working_setting = getenv("LAPLACE_WORKING_SET_BYTES");
        if (working_setting && *working_setting) {
            char *end; errno=0; unsigned long long value=strtoull(working_setting,&end,10);
            if (errno || *end || *working_setting=='-' || !value) { fputs("LAPLACE_WORKING_SET_BYTES must be a positive byte budget\n",stderr); return 2; }
            working_bytes=(uint64_t)value;
        }
    }
    PGconn *batch_pg = NULL;
    StreamWindow window = {.conninfo=conninfo, .threads=threads, .fold=fold, .stats=&st, .budget=working_bytes};
    StreamLoad *streams = calloc((size_t)nfiles, sizeof *streams);
    if (nfiles && !streams) { perror("source stream loaders"); return 1; }
    SourceCompletion completion = {.conninfo=conninfo, .threads=threads, .show=show_claims, .loading=do_load,
        .fold=fold, .stats=&st, .events=&nev, .window=&window};
    /* Inspection has no persisted backing for projected key products. Only
     * sources without declarations or references can release each window;
     * entity dumps also need their complete requested graph. */
    int independent_preview = !do_load && !entities;
    for (int i=0; i<nfiles && independent_preview; i++) {
        const Recipe *recipe = files[i].recipe;
        if (!files[i].skipped && (say_has_keys(recipe) || say_reads_source_keys(recipe) || say_refers(recipe,0)))
            independent_preview = 0;
    }
    /* Ordinary inspection and claim inspection share the streaming
     * decomposer. Only independent records can release a completed window. */
    say_source_begin();
    uint64_t *size = calloc((size_t)nfiles, 8);
    for (int i = 0; i < nfiles; i++) size[i] = input_bytes(&files[i]);
    #define CLOSE_BATCH_PG() do { finish_window(&window); load_stop_publisher(&st); if (batch_pg) { PQfinish(batch_pg); batch_pg = NULL; } } while (0)
    if (progress_open(files, nfiles, &st, size, do_load, &batch_pg, conninfo, conninfo != default_conninfo)) { CLOSE_BATCH_PG(); return 1; }
    if(do_load){load_budget(working_bytes);load_begin(conninfo,threads);chess_cache_database(conninfo);math_cache_database(conninfo,db_recorded);}   /* what of the chess/math perf-caches it holds: asked once, when first wanted */
    #define SHOW(F) do { if (show_claims) show_record_events(F); } while (0)
    /* What was read of a file is kept for its content; a file read to its end gets its trunk. */
    #define WHOLE(F) do { File *f_ = (F); if (!f_->partial) file_close(f_); } while (0)
    const uint64_t quantum = lp_record_window_bytes();
    uint64_t target = working_bytes < batch ? working_bytes : batch;
    if (os_config()->stream_budget_bytes && os_config()->stream_budget_bytes < target)
        target = os_config()->stream_budget_bytes;
    /* Streaming holds at most two tables in flight (active producer + one
     * handed-off TableImage), never threads copies. Dividing by threads
     * starved high-core CPUs (32 MiB on 32T instead of 512 MiB). */
    window.budget = target >= 2u ? (target / 2u) : 1u;
    const char *work_env = getenv("LAPLACE_WORKING_SET_BYTES");
    const char *rec_win_env = getenv("LAPLACE_RECORD_WINDOW_BYTES");
    int explicit_working = os_config()->working_set_bytes > 0 || os_config()->stream_budget_bytes > 0 || (work_env && *work_env);
    int explicit_rec_win = os_config()->record_window_bytes > 0 || (rec_win_env && *rec_win_env);
    window.input_limit = (!explicit_working && explicit_rec_win && quantum < window.budget) ? quantum : window.budget;
    if (target > quantum) target = quantum;
    InputFlow flow = {.bytes=target, .readers=threads, .loading=do_load,
        .preview=independent_preview, .show=show_claims,
        .independent=do_load>0 && threads>1 && !entities && !show_claims,
        .parallel_files=threads > 1 && nfiles > 1 &&
            !os_config()->record_window_bytes && !os_config()->stream_budget_bytes};
    FileFlow file_flow={0};
    for (int a0 = 0; a0 < nfiles; ) {
        int handed_off=0;
        uint64_t sum = 0;
        flow.preview = independent_preview;
        int streaming = stream_input(&flow, files+a0, size[a0]);
        if (!streaming && do_load && stream_window_flush(&window)) { CLOSE_BATCH_PG(); ingest_failed(&st, NULL, "stream window flush failed"); return 1; }
        if(do_load && a0 && (depth[a0]!=depth[a0-1] || say_reads_source_keys(files[a0].recipe)))finish_window(&window);
        int readers=0;
        int b0 = streaming ? a0+1 : read_team_end(&flow,files,depth,size,a0,nfiles,&sum,&readers);
        if (streaming) sum = quantum;
        table_size(sum);
        double td = now();
        StreamLoad *stream = &streams[a0];
        *stream = (StreamLoad){.conninfo=conninfo, .threads=threads, .show=show_claims, .loading=do_load, .file=&files[a0],
            .fold=fold, .stats=&st, .events=&nev, .source_seconds=&completion.database_seconds, .window=&window};
        if(readers){
            if(read_independent(&window,files,size,a0,b0,readers,&file_flow,&t_dec,&nev)){
                CLOSE_BATCH_PG();ingest_failed(&st, NULL,"file publication failed");return 1;
            }
            /* file_frontier sets known after the reader has consumed and
             * verified the input. Reusing structure does not undo that read. */
            for(int i=a0;i<b0;i++)if(!files[i].skipped && files[i].exact>0){bytes+=files[i].bytes;done++;}
            handed_off=1;
        } else if (streaming) {
            File *file = &files[a0]; file->emit = stream_record_batch; file->emit_context = stream;
            file->emit_budget = window.budget;
            progress_file("file-start", file);
            file_stream_begin(file); decompose_file(CTX[0], file);
            if (!file->partial) { file->emit = NULL; file->emit_context = NULL; }
            bytes += file->bytes; done++;
            t_dec += now() - td - stream->database_seconds;
        } else {
        int declares_keys = 0, reads_keys = 0;
        for (int i = a0; i < b0; i++) {
            declares_keys |= say_has_keys(files[i].recipe);
            reads_keys |= say_reads_source_keys(files[i].recipe);
        }
        int ordered = declares_keys && reads_keys;
        if (ordered) {
            /* Publish source-rank declarations across files first (keys_field_put is
             * lock-free and canonical-rank ordered by file->order), deferring cross-record
             * reads until source_drain resolves the full fixed point in parallel. */
            int active_ord = 0;
            for (int i = a0; i < b0; i++)
                if (!files[i].known && !files[i].skipped) active_ord++;
            if (active_ord > 1 && threads > 1) {
                int n_batch = b0 - a0;
                int *ord_idx = malloc(sizeof(int) * (size_t)n_batch);
                for (int i = a0; i < b0; i++) ord_idx[i - a0] = i;
                by_size_of = size; lp_sort(ord_idx, (size_t)n_batch, sizeof(int), by_size);
                int ord_threads = active_ord < threads ? active_ord : threads;
                say_source_defer_reads(1);
                #pragma omp parallel for num_threads(ord_threads) schedule(dynamic, 1)
                for (int o = 0; o < n_batch; o++) {
                    int i = ord_idx[o];
                    if (files[i].known || files[i].skipped) continue;
                    progress_file("file-start", &files[i]);
                    decompose_file(CTX[omp_get_thread_num()], &files[i]);
                }
                say_source_defer_reads(0);
                free(ord_idx);
                for (int i = a0; i < b0; i++) {
                    if (files[i].known || files[i].skipped) continue;
                    bytes += files[i].bytes; done++;
                }
                if (progress_console()) fprintf(stderr, "\r  %d/%d files  %.1f MB  %.1f MB/s  %'llu nodes   ", done, nfiles, bytes / 1e6, bytes / 1e6 / (now() - t), (unsigned long long)table_count());
            } else {
                for (int i = a0; i < b0; i++) {
                    if (files[i].known || files[i].skipped) continue;
                    progress_file("file-start", &files[i]);
                    decompose_file(CTX[0], &files[i]); bytes += files[i].bytes; done++;
                    if (!files[i].partial && (files[i].incomplete || files[i].invalid)) { b0 = i + 1; break; }
                }
            }
            t_dec += now() - td;
        } else {
        /* Longest first: classify active files into record-parallel (run outside
         * an outer OpenMP team so read_laid() + parallel outer parsing use all
         * worker lanes with zero idle spin-wait) vs file-parallel (bounded to
         * min(n_fp, threads) so spare threads never spin idle in libiomp5). */
        int n_batch = b0 - a0;
        int *order = malloc(sizeof(int) * (size_t)n_batch);
        int *rec_par = malloc(sizeof(int) * (size_t)n_batch);
        int *file_par = malloc(sizeof(int) * (size_t)n_batch);
        for (int i = a0; i < b0; i++) order[i - a0] = i;
        by_size_of = size; lp_sort(order, (size_t)n_batch, sizeof(int), by_size);
        int active_files = 0, n_rp = 0, n_fp = 0;
        uint64_t active_bytes = 0;
        for (int o = 0; o < n_batch; o++) {
            int i = order[o];
            if (files[i].known || files[i].skipped) continue;
            active_files++; active_bytes += size[i];
        }
        for (int o = 0; o < n_batch; o++) {
            int i = order[o];
            if (files[i].known || files[i].skipped) continue;
            int compiled_laid = say_input_compiled(files[i].recipe) && !(files[i].recipe && files[i].recipe->native);
            if (active_files == 1 ||
                (compiled_laid && size[i] > active_bytes - size[i])) {
                rec_par[n_rp++] = i;
            } else {
                file_par[n_fp++] = i;
            }
        }
        if (n_fp == 1) { rec_par[n_rp++] = file_par[0]; n_fp = 0; }
        for (int o = 0; o < n_rp; o++) {
            int i = rec_par[o];
            progress_file("file-start", &files[i]);
            decompose_file(CTX[0], &files[i]);
            bytes += files[i].bytes; done++;
            if (progress_console()) fprintf(stderr, "\r  %d/%d files  %.1f MB  %.1f MB/s  %'llu nodes   ", done, nfiles, bytes / 1e6, bytes / 1e6 / (now() - t), (unsigned long long)table_count());
        }
        if (n_fp >= 2) {
            int fp_threads = n_fp < threads ? n_fp : threads;
            #pragma omp parallel num_threads(fp_threads)
            #pragma omp single
            for (int o = 0; o < n_fp; o++) {
                int i = file_par[o];
                #pragma omp task firstprivate(i)
                {
                    progress_file("file-start", &files[i]);
                    decompose_file(CTX[omp_get_thread_num()], &files[i]);
                    #pragma omp critical
                    {
                        bytes += files[i].bytes; done++;
                        if(progress_console()) fprintf(stderr, "\r  %d/%d files  %.1f MB  %.1f MB/s  %'llu nodes   ", done, nfiles, bytes / 1e6, bytes / 1e6 / (now() - t), (unsigned long long)table_count());
                    }
                }
            }
        }
        free(file_par); free(rec_par); free(order); t_dec += now() - td;
        }
        }
        /* The team has joined. Report each failed input before admitting
         * the source, including when peers already staged private work. */
        File *failed_input = NULL;
        for (int i=a0; i<b0; i++) {
            File *file=files+i;
            if (!file->read_error) continue;
            progress_write("file-failed",file,NULL,file->read_error);
            if (!failed_input) failed_input=file;
        }
        if (failed_input) {
            char error[1024];
            snprintf(error,sizeof error,"%s: %s",failed_input->read_error,failed_input->path);
            fprintf(stderr,"ingest: %s\n",error);
            CLOSE_BATCH_PG();
            ingest_failed(&st, NULL,error);
            free(window.roots); free(window.events.e); free(window.complete); free(streams);
            fold_free(fold);
            return 2;
        }
        td = now();
        /* The provider compared with the original buffer before releasing it.
         * Verification never opens and reads the source a second time. */
        for (int i = a0; i < b0; i++) {
            if (files[i].exact < 0) { mism++; continue; }
            if (files[i].skipped || (files[i].known && !readers)) continue;
            if (files[i].exact) exact++;
            else { mism++; fprintf(stderr, "  %s: does not recompose\n", files[i].path); }
            if (!files[i].partial && (cli_trunks || os_config()->trunks)) { char id[33]; id_text(&files[i].trunk.id, id); fprintf(stderr, "  trunk %s  %s\n", id, files[i].path); }
        }
        t_rec += now() - td;
        if (mism) { CLOSE_BATCH_PG(); fputs("ingest: source verification failed; no witness is published\n", stderr); ingest_failed(&st, NULL, "source verification failed: byte mismatch"); return 1; }
        for (int i = a0; i < b0; i++) { if (!readers && !files[i].known && !files[i].skipped) WHOLE(&files[i]); nev += files[i].ev.n; SHOW(&files[i]); }
        /* Fail fast when any completed file already carries terminal semantic omissions or incomplete parts;
         * continuing through remaining files and streaming PostgreSQL flushes only wastes hours before rejection. */
        {
            uint64_t fail_inc = 0; int fail_inv = 0;
            for (int i = a0; i < b0; i++) {
                if (files[i].known || files[i].skipped || files[i].partial) continue;
                fail_inc += files[i].incomplete;
                if (files[i].invalid) fail_inv = 1;
            }
            if (fail_inc || fail_inv) {
                uint64_t fail_om = say_obligations(stdout);
                extern uint64_t records_differ(void), say_unplaced(void), say_refused(void);
                char errmsg[512];
                snprintf(errmsg, sizeof errmsg, "ingest rejected: incomplete_parts=%llu semantic_omissions=%llu metadata_conflicts=%llu unplaced_claims=%llu refused_parts=%llu byte_mismatches=%d (stopped after %s)",
                        (unsigned long long)fail_inc, (unsigned long long)fail_om,
                        (unsigned long long)records_differ(), (unsigned long long)say_unplaced(),
                        (unsigned long long)say_refused(), mism, files[a0].path);
                fprintf(stderr, "%s; source and observation windows were not published\n", errmsg);
                free(window.roots); free(window.events.e); free(window.complete); free(streams);
                fold_free(fold); CLOSE_BATCH_PG(); ingest_failed(&st, NULL, errmsg); return 1;
            }
        }
        if (entities) show_entities(&batch_pg, conninfo, asking, cli_trunks || os_config()->trunks);
        if (do_load && !readers) {
            if (streaming) {
                if (stream_window_add(&window, &files[a0])) { CLOSE_BATCH_PG(); ingest_failed(&st, NULL, "stream window persistence failed"); return 1; }
            } else {
                /* File identity prunes physicality writes only. Each verified file
                 * has its own fresh events, even after a prior interrupted load. */
                fold_events(fold, files + a0, b0 - a0);
                finish_window(&window);
                /* Unresolved source continuations can still need this table
                 * during say_source_poll. Only hand off a closed reading. */
                handed_off=b0<nfiles;
                for(int i=a0;i<b0;i++)if(files[i].partial || say_has_keys(files[i].recipe) ||
                    say_reads_source_keys(files[i].recipe) || say_refers(files[i].recipe,0))handed_off=0;
                if (load_window(conninfo, threads, files + a0, b0 - a0, NULL, (size_t)(b0 - a0), &st,handed_off)) { CLOSE_BATCH_PG(); ingest_failed(&st, NULL, "database load failed"); return 1; }
                if(handed_off)submit_files(&window,files+a0,NULL,(size_t)(b0-a0));
            }
        }
        /* Preview completion requires the file ID assigned by WHOLE.
         * Handed-off closures report completion only after their join. */
        if (!do_load || (!streaming && !handed_off)) for (int i = a0; i < b0; i++) progress_file("file-composed", &files[i]);
        progress_file("progress", &files[a0]);
        for (int i = a0; i < b0; i++) if (files[i].partial) { free(files[i].ev.e); files[i].ev = (Events){0}; }
        td = now(); double database_before = completion.database_seconds;
        /* Keep the active NODE[] table intact while source_drain invokes
         * source_file_ready across all already-materialized pending files;
         * flushing mid-loop via table_handoff() would empty NODE[] before
         * subsequent files in the same drain fold their claims and roots. */
        window.defer_flush = 1;
        int poll_rc = say_source_poll(source_file_ready, &completion);
        window.defer_flush = 0;
        if (poll_rc) { CLOSE_BATCH_PG(); ingest_failed(&st, NULL, "source dependency completion failed"); return 1; }
        if (completion.rejected) break;
        /* Evict pair-scoped keys once a pair finishes and no upcoming file
         * or pending pipeline references that pair. */
        if (!say_source_has_pending()) {
            PairBinding cur_pair = {0};
            if (lp_say_pair_binding(files[b0 - 1].recipe, files[b0 - 1].path, &cur_pair) &&
                cur_pair.role == PAIR_ROLE_PARTNER) {
                int still_needed = 0;
                for (int ni = b0; ni < nfiles && !still_needed; ni++) {
                    PairBinding np = {0};
                    if (lp_say_pair_binding(files[ni].recipe, files[ni].path, &np) &&
                        !strcmp(np.pair, cur_pair.pair))
                        still_needed = 1;
                }
                if (!still_needed) keys_reset_pair();
            }
        }
        if (do_load && stream_window_over_budget(&window) && stream_window_flush(&window)) {
            CLOSE_BATCH_PG(); ingest_failed(&st, NULL, "stream window flush failed"); return 1;
        }
        t_dec += now() - td - (completion.database_seconds - database_before);
        batches++;
        if (b0 < nfiles) {
            for (int i = a0; i < b0; i++) { free(files[i].ev.e); memset(&files[i].ev, 0, sizeof files[i].ev); }
            /* The verified file roots are by value. Once claims have been
             * emitted and continuations drained, an independent preview
             * needs no earlier nodes to read the next batch. */
            if (independent_preview) {
                for (int i=a0; i<b0; i++) if (files[i].partial) independent_preview = 0;
                if (independent_preview) table_reset();
            }
            if (do_load && !streaming) { if (stream_window_flush(&window)) { CLOSE_BATCH_PG(); ingest_failed(&st, NULL, "stream window flush failed"); return 1; } if(!handed_off)table_reset(); }
        }
        a0 = b0;
    }
    double source_finish = now(), database_before = completion.database_seconds;
    window.defer_flush = 1;
    int end_rc = completion.rejected ? 0 : say_source_end(source_file_ready, &completion);
    window.defer_flush = 0;
    if (completion.rejected) {
        char error[1024];
        extern uint64_t records_differ(void), say_unplaced(void), say_refused(void);
        snprintf(error, sizeof error, "ingest rejected: incomplete_parts=%llu semantic_omissions=%llu metadata_conflicts=%llu unplaced_claims=%llu refused_parts=%llu byte_mismatches=%d (deferred file %s)",
                 (unsigned long long)completion.incomplete, (unsigned long long)say_obligations(stdout),
                 (unsigned long long)records_differ(), (unsigned long long)say_unplaced(),
                 (unsigned long long)say_refused(), mism, completion.rejected->path);
        fprintf(stderr, "%s; source and observation windows were not published\n", error);
        CLOSE_BATCH_PG(); ingest_failed(&st, NULL, error);
        free(window.roots); free(window.events.e); free(window.complete); free(streams);
        fold_free(fold); return 1;
    }
    if (end_rc) { CLOSE_BATCH_PG(); ingest_failed(&st, NULL, "source finalization failed"); return 1; }
    report_quarantine_summary(files, nfiles);
    t_dec += now() - source_finish - (completion.database_seconds - database_before);
    if (do_load && stream_window_flush(&window)) { CLOSE_BATCH_PG(); ingest_failed(&st, NULL, "final stream window flush failed"); return 1; }
    if (do_load) printf("\n  streaming persistence: %'llu shared working windows, resident budget %'llu bytes\n",
        (unsigned long long)window.flushes, (unsigned long long)window.budget);
    if (do_load) printf("  file persistence: %llu independent handoffs, %llu while other files still composing\n",
        (unsigned long long)file_flow.submitted,(unsigned long long)file_flow.early);
    if (do_load) printf("  file writers: %llu direct windows, %llu simultaneous merges, %.3f s waiting for a connection\n",
        (unsigned long long)st.inline_files,(unsigned long long)st.file_merge_peak,st.t_pool_wait);
    if (do_load) printf("  reader activity: %d simultaneous readers, %llu lane refills\n",
        file_flow.peak,(unsigned long long)file_flow.refills);
    fflush(stdout);
    CLOSE_BATCH_PG();
    free(window.roots); free(window.events.e); free(window.complete);
    free(streams);
    #undef SHOW
    #undef WHOLE
    fputc('\n', stderr);
    extern uint64_t table_total(void), table_hits(void);
    printf("\n== decomposition: %d files, %.1f MB, content recomposed byte for byte or curated %d, mismatched %d%s\n", done, bytes / 1e6, exact, mism, batches > 1 ? ", a batch at a time" : "");
    if (do_load) printf("   files reusing a stored trunk with testimony from this reading: %'llu\n", (unsigned long long)st.known);
    printf("   %'llu compositions, %'llu reused; %'llu claims said by records\n",(unsigned long long)table_total(), (unsigned long long)table_hits(), (unsigned long long)nev);
    {
        uint64_t total_q = total_quarantined_records(files, nfiles);
        if (total_q) printf("   %'llu upstream-defective records quarantined within declared tolerance\n", (unsigned long long)total_q);
    }
    uint64_t incomplete = !aligned_inputs(files, nfiles);
    for (int i=0; i<nfiles; i++) incomplete+=files[i].incomplete;
    uint64_t omissions=say_obligations(stdout);
    extern uint64_t records_differ(void), say_unplaced(void), say_refused(void);
    uint64_t conflicts=records_differ(), unplaced=say_unplaced(), refused=say_refused();
    if (incomplete || omissions || conflicts || unplaced || refused || mism) {
        char errmsg[512];
        snprintf(errmsg, sizeof errmsg, "ingest rejected: incomplete_parts=%llu semantic_omissions=%llu metadata_conflicts=%llu unplaced_claims=%llu refused_parts=%llu byte_mismatches=%d",
            (unsigned long long)incomplete,(unsigned long long)omissions,(unsigned long long)conflicts,(unsigned long long)unplaced,(unsigned long long)refused,mism);
        fprintf(stderr,"%s; source and observation windows were not published\n", errmsg);
        fold_free(fold); ingest_failed(&st, NULL,errmsg); return 1;
    }
    uint64_t comp_total_final = table_total(), comp_reused_final = table_hits();
    double pub_total_s = st.t_publish;
    progress_set_phases(comp_total_final, comp_reused_final, t_dec, t_rec, st.t_dedup, st.t_copy, pub_total_s, st.t_index);
    printf("\n== phases\n");
    printf("  %-44s %8.2f s   %8.1f MB/s\n", "decompose (all threads)", t_dec, bytes / 1e6 / (t_dec > 0 ? t_dec : 1));
    printf("  %-44s %8.2f s\n", "recompose and compare", t_rec);
    if (!do_load) { fold_free(fold); progress_end(mism ? "failed" : "complete", NULL, mism ? "source verification failed" : NULL); return mism ? 1 : 0; }
    printf("  %-44s %8.2f s   %'llu IDs checked in %llu rounds, %'llu subtrees already recorded\n", "deduplication, trunk to leaf", st.t_dedup,
           (unsigned long long)st.checked, (unsigned long long)st.rounds, (unsigned long long)st.found);
    printf("  %-44s %8.2f s   %'llu entities, %'llu paths (%'.0f rows/s)\n", "structure persistence", st.t_copy,
           (unsigned long long)st.ent_rows, (unsigned long long)st.phy_rows, (st.ent_rows + st.phy_rows) / (st.t_copy > 0 ? st.t_copy : 1));
    printf("    %llu stored path masks checked, %llu redundant writes avoided\n",
        (unsigned long long)st.mask_probes,(unsigned long long)st.mask_hits);
    printf("    %-42s %8.2f s\n", "Native selection and dependency order", st.t_prepare);
    printf("    %-42s %8.2f s   overlaps publication\n", "parallel staging COPY (wave maxima)", st.t_transfer);
    printf("    %-42s %8.2f s   %llu closed dependency waves, up to %llu writers\n", "parallel paired publication (wave maxima)", st.t_publish, (unsigned long long)st.publish_waves, (unsigned long long)st.publish_lanes);
    printf("    %llu stage merges, largest %llu rows, %llu estimated payload bytes (target %llu)\n",
        (unsigned long long)st.merge_calls, (unsigned long long)st.max_merge_rows,
        (unsigned long long)st.max_merge_bytes, (unsigned long long)lp_db_publish_grain());
    if (st.t_index > 0.0) printf("    %-42s %8.2f s   included in structure persistence\n", "wave-boundary GIN maintenance", st.t_index);
    printf("  %-44s %8.2f s   %'llu staged rows\n", "private observation windows", st.t_sem,(unsigned long long)st.staged);
    printf("    %llu presence calls, %llu cached roots, %llu handed-off windows, %llu publisher starts, %.3f s before join, %.3f s waiting\n",
        (unsigned long long)st.presence_calls,(unsigned long long)st.cached,(unsigned long long)st.queued_windows,
        (unsigned long long)st.publisher_starts,st.t_overlap,st.t_wait);
    fflush(stdout);
    SourceGroup *witness_groups = NULL;
    size_t nwitness_groups = 0;
    { const Source *one = NULL; int many = 0; Ref trunk;                    /* one source, every file of it recorded: its trunk, last of all */
      for (int i = 0; i < nfiles; i++) { if (files[i].skipped) continue; if (!files[i].source) { many = 1; break; } if (!one) one = files[i].source; else if (one != files[i].source) many = 1; }
      /* The witness is the source's trunk (Semantics: Attestations, Witnesses): its trust and lineage are the source's,
       * keyed by it, and every claim the source says plays at that trust. A recipe that names a class or lineage of its
       * own under the source is said, and not used: a trunk has one of each. */
      double trust = one && !many ? one->trust : 0; int differs = 0;
      for (int i = 0; i < nfiles; i++) if (!files[i].skipped && !files[i].known) { if (!one || many) { trust = files[i].trust; break; } differs += files[i].trust != one->trust || files[i].has_lineage != !!one->lineage[0]; }
      if (differs && do_load > 0) printf("  %d files are of recipes naming a class or lineage of their own: the witness is the source's trunk, and its are the source's (trust %.3f)\n", differs, trust);
      { extern uint64_t records_differ(void), say_unplaced(void); uint64_t rd = records_differ(), un = say_unplaced();
        if (rd) printf("  %'llu records met again said otherwise (another outcome or place for a claim): the first is kept\n", (unsigned long long)rd);
        if (un) printf("  %'llu claims could be put in no record: their provenance is lost\n", (unsigned long long)un); }
      fold_free(fold); fold = NULL;
      if (one && !many && !mism && !of) { table_reset(); table_size(64u << 20);   /* the last batch is written: an empty table for the trunk alone */
          int trunk_rc = source_has_witness_template(one)
              ? source_group_trunks(one, files, nfiles, &witness_groups, &nwitness_groups, &trunk)
              : source_trunk(one, files, nfiles, &trunk);
          if (trunk_rc < 0) { free(witness_groups); ingest_failed(&st, NULL, "source witness grouping failed"); return 1; }
          if (trunk_rc > 0) {
              File sf; memset(&sf, 0, sizeof sf); sf.path = one->name; sf.trunk = trunk; sf.file = trunk; sf.has_file = 1;
              sf.trust = trust;
              if (!nwitness_groups) sf.source = one;
              /* Source lineage belongs to the declaration even when all
               * file structures already exist. Stage its entity too. */
              if (one->lineage[0]) {
                  sf.lineage=text_ref(CTX[0],(const uint8_t *)one->lineage,strlen(one->lineage));
                  sf.has_lineage=1;
              }
              Fold *meta_fold = NULL;
              if (nwitness_groups > 0) {
                  for (size_t g = 0; g < nwitness_groups; g++) {
                      if (!witness_groups[g].has_lang) continue;
                      Event ev = { .claim = witness_groups[g].lang_claim.id, .witnessed = witness_groups[g].lang_claim.id,
                                   .score = 1.0f, .kind = EV_CLAIM, .run = 1 };
                      ev_push(&sf.ev, &ev);
                  }
                  if (sf.ev.n > 0) {
                      meta_fold = fold_new();
                      fold_events(meta_fold, &sf, 1);
                  }
              }
              progress_phase("source-trunk", &trunk.id);
              LoadStats ss = { 0 }; double ts = now();
              int lrc = load(conninfo, threads, &sf, 1, &ss);
              free(sf.ev.e);
              if (meta_fold) fold_free(meta_fold);
              if (lrc) { free(witness_groups); ingest_failed(&st, &trunk.id, "source trunk load failed"); return 1; }
              printf("  %-44s %8.2f s   %s%s\n", "the source's trunk", now() - ts, source_called(one), ss.ent_rows ? "" : ": already recorded");
              if (nwitness_groups > 0) printf("  %-44s %zu independent group witnesses\n", "witness groups", nwitness_groups);
              st.ent_rows += ss.ent_rows; st.phy_rows += ss.phy_rows;fflush(stdout); 
              { char hx[33]; id_text(&trunk.id, hx); printf("  %-44s %s\n", "its ID, the witness", hx); }
              witness_trunk = trunk.id; witness_trust = trust; has_witness_trunk = 1; witness_supersedes = one->supersede;
              witness_lineage=sf.lineage.id; has_witness_lineage=sf.has_lineage; }
          else printf("  the source's trunk: none, since its source file names no record (witness or called): what it says is held by its files' trunks, and no witness holds them\n");
          table_reset(); }
      else if (do_load > 0 && nev) printf("  no source's trunk (%s): what these files say is held by their trunks, and no witness holds them\n", of ? "a part of a source" : many ? "files of several sources, or of none" : "a file did not recompose"); }
    if (do_load > 0 && !mism) {
        LoadWitness *roots = calloc(nwitness_groups + (size_t)nfiles + 2, sizeof *roots); size_t nr = 0;
        if (has_witness_trunk) {
            roots[nr++] = (LoadWitness){.id=witness_trunk, .lineage=witness_lineage,
                .trust=witness_trust, .has_lineage=has_witness_lineage};
            for (size_t g = 0; g < nwitness_groups; g++) {
                roots[nr++] = (LoadWitness){.id=witness_groups[g].trunk.id, .lineage=witness_lineage,
                    .trust=witness_trust, .has_lineage=has_witness_lineage};
            }
        }
        else if (!of) {
            lp_idmap *seen = lp_idmap_new();
            for (int i=0; i<nfiles; i++) {
                if (files[i].skipped || files[i].source || !files[i].has_file) continue;
                if (files[i].trust == 0.0) continue;   /* no class declared: content, not a witness */
                bool fresh; lp_idmap_put(seen, &files[i].file.id, &fresh); if (!fresh) continue;
                roots[nr++] = (LoadWitness){.id=files[i].file.id, .lineage=files[i].lineage.id,
                    .trust=files[i].trust, .has_lineage=files[i].has_lineage};
            }
            lp_idmap_free(seen);
        }
        free(witness_groups); witness_groups = NULL; nwitness_groups = 0;
        double publication_started=now(), gin_before=st.t_index;
        progress_phase("source-publication", has_witness_trunk ? &witness_trunk : NULL);
        /* Completed input windows already sent their testimony. There are
         * no unparsed stored files to recover at registration. */
        if (load_register(conninfo, threads, roots, nr, NULL, 0) || merge(conninfo, threads, &st)) { free(roots); ingest_failed(&st, has_witness_trunk ? &witness_trunk : NULL, "source publication merge failed"); return 1; }
        printf("  %-44s %8.2f s\n", "source publication", now()-publication_started);
        pub_total_s += now() - publication_started;
        progress_set_phases(comp_total_final, comp_reused_final, t_dec, t_rec, st.t_dedup, st.t_copy, pub_total_s, st.t_index);
        if(st.t_index > gin_before)printf("    %-42s %8.2f s   included in source publication\n", "GIN maintenance", st.t_index - gin_before);
        free(roots);
        if (has_witness_trunk && witness_supersedes) {
            /* The new source and its standings are committed. Report them
             * before waiting for reclamation of the prior source. */
            progress_phase("retiring-prior-witness", &witness_trunk);
            if (forget_superseded(conninfo, threads, &witness_trunk)) {
                ingest_failed(&st, &witness_trunk, "supersede eviction failed");
                return 1;
            }
        }
    }
    #undef CLOSE_BATCH_PG
    printf("\n== total %.1f s\n", now() - T);
    int journal_failed = progress_end("complete",has_witness_trunk ? &witness_trunk : NULL, NULL);
    release_inputs(files, nfiles);
    return mism || journal_failed ? 1 : 0;
}
