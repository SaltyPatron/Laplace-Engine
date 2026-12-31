/* Optional operational progress for a supervising application. Content,
 * identity and evidence remain owned by the ordinary ingestion pipeline. */
#include <math.h>
#include <stddef.h>
#include <time.h>
#include "laplace/json.h"

typedef struct { uint64_t bytes, records, disk; } InputProgress;

static struct {
    FILE *out;
    PGconn *journal;
    lp_buf frames;
    double last_write;
    double last_window_log;
    int journal_failed;
    File *files;
    int nfiles;
    unsigned char *state;
    int total, done;
    int explicit_out;
    uint64_t bytes;
    uint64_t bytes_total;
    uint64_t disk_total;
    uint64_t disk_done;
    InputProgress *reported;
    uint64_t *file_sizes;
    uint64_t *disk_sizes;
    unsigned char *is_gz;
    const File *active_file;
    double started_at;
    LoadStats *stats;
    const char *source;
    const char *run_kind;
    char generation[sizeof("4294967295/4294967295/4294967295")];
    char run_id[64];
    char parent_run_id[64];
    char trace_id[128];
    char host[128];
    long pid;
    uint64_t records_done;
    uint64_t compositions_total;
    uint64_t compositions_reused;
    int64_t decompose_ms;
    int64_t verify_ms;
    int64_t dedup_ms;
    int64_t copy_ms;
    int64_t publish_ms;
    int64_t gin_ms;
    int has_phases;
} ingest_progress;

/* A supervising application renders the structured stream. Carriage-return
 * status belongs only to a terminal, never to redirected CI/service logs. */
static int progress_console(void){
    return !ingest_progress.explicit_out && isatty(fileno(stderr));
}

static void progress_mkdirs(const char *path) {
    char buf[4200];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *c = buf; *c; c++) {
        if (*c == '/' || *c == '\\') {
            if (c == buf) continue;
            if (c == buf + 2 && buf[1] == ':') continue;
            char saved = *c;
            *c = 0;
            mkdir(buf, 0775);
            *c = saved;
        }
    }
    mkdir(buf, 0775);
}

static void progress_iso_utc(char out[32]) {
    time_t sec = time(NULL);
    struct tm tm_utc;
#ifdef _WIN32
    gmtime_s(&tm_utc, &sec);
#else
    gmtime_r(&sec, &tm_utc);
#endif
    strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
}

static uint64_t progress_splitmix64(uint64_t *state) {
    uint64_t z = (*state += UINT64_C(0x9e3779b97f4a7c15));
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return z ^ (z >> 31);
}

static void progress_make_uuid(char out[37]) {
    static uint64_t seq = 0;
    uint64_t seed = (uint64_t)time(NULL) ^ ((uint64_t)(long)getpid() << 32)
                  ^ (uint64_t)(now() * 1e9) ^ (uint64_t)(uintptr_t)out ^ (++seq * UINT64_C(0x517cc1b727220a95));
    uint64_t hi = progress_splitmix64(&seed);
    uint64_t lo = progress_splitmix64(&seed);
    unsigned char b[16];
    for (int i = 0; i < 8; i++) {
        b[i]     = (unsigned char)(hi >> (56 - 8 * i));
        b[8 + i] = (unsigned char)(lo >> (56 - 8 * i));
    }
    b[6] = (unsigned char)((b[6] & 0x0F) | 0x40);
    b[8] = (unsigned char)((b[8] & 0x3F) | 0x80);
    snprintf(out, 37,
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
        b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

static void progress_write_msg(const char *event, File *file, const lp_id *source_id, const char *error, const char *message) {
    if (!ingest_progress.out && !ingest_progress.journal) return;
    lp_buf frame = {0}; lp_buf *out = &frame;
    char ts[32];
    progress_iso_utc(ts);
    double elapsed_s = now() - ingest_progress.started_at;
    uint64_t elapsed_ms = elapsed_s > 0.0 ? (uint64_t)(elapsed_s * 1000.0) : 0;
    lp_buf_cstr(out, "{\"event\":"); lp_json_cstr(out, event);
    lp_buf_cstr(out, ",\"ts\":"); lp_json_cstr(out, ts);
    lp_buf_cstr(out, ",\"run_id\":"); lp_json_cstr(out, ingest_progress.run_id);
    if (*ingest_progress.parent_run_id) { lp_buf_cstr(out, ",\"parent_run_id\":"); lp_json_cstr(out, ingest_progress.parent_run_id); }
    if (*ingest_progress.trace_id) { lp_buf_cstr(out, ",\"trace_id\":"); lp_json_cstr(out, ingest_progress.trace_id); }
    if (ingest_progress.run_kind) { lp_buf_cstr(out, ",\"run_kind\":"); lp_json_cstr(out, ingest_progress.run_kind); }
    lp_buf_fmt(out, ",\"pid\":%ld,\"host\":", ingest_progress.pid); lp_json_cstr(out, ingest_progress.host);
    if (ingest_progress.source) { lp_buf_cstr(out, ",\"source\":"); lp_json_cstr(out, ingest_progress.source); }
    if (!strcmp(event, "inventory")) {
        if (*ingest_progress.generation) {
            lp_buf_cstr(out, ",\"scope\":"); lp_json_cstr(out, ingest_progress.run_kind ? ingest_progress.run_kind : "recipe");
            lp_buf_cstr(out, ",\"substrate_generation\":");
            lp_json_cstr(out, ingest_progress.generation);
        } else lp_buf_cstr(out, ",\"scope\":\"input\"");
    }
    uint64_t rec_sum = ingest_progress.records_done;
    lp_buf_fmt(out, ",\"files_total\":%d,\"files_done\":%d,\"bytes_done\":%llu,\"bytes_total\":%llu,\"elapsed_ms\":%llu,\"entities\":%llu,\"physicalities\":%llu,\"records_done\":%llu",
        ingest_progress.total, ingest_progress.done,
        (unsigned long long)ingest_progress.bytes,
        (unsigned long long)ingest_progress.bytes_total,
        (unsigned long long)elapsed_ms,
        (unsigned long long)ingest_progress.stats->ent_rows,
        (unsigned long long)ingest_progress.stats->phy_rows,
        (unsigned long long)rec_sum);
    lp_buf_fmt(out, ",\"presence_rounds\":%llu,\"presence_calls\":%llu,\"presence_ids\":%llu,\"cached_roots\":%llu,\"staged_observations\":%llu,\"compositions_total\":%llu,\"compositions_reused\":%llu",
        (unsigned long long)ingest_progress.stats->rounds,
        (unsigned long long)ingest_progress.stats->presence_calls,
        (unsigned long long)ingest_progress.stats->checked,
        (unsigned long long)ingest_progress.stats->cached,
        (unsigned long long)ingest_progress.stats->staged,
        (unsigned long long)ingest_progress.compositions_total,
        (unsigned long long)ingest_progress.compositions_reused);
    if (ingest_progress.has_phases) {
        lp_buf_fmt(out, ",\"decompose_ms\":%lld,\"verify_ms\":%lld,\"dedup_ms\":%lld,\"copy_ms\":%lld,\"publish_ms\":%lld,\"gin_ms\":%lld",
            (long long)ingest_progress.decompose_ms, (long long)ingest_progress.verify_ms,
            (long long)ingest_progress.dedup_ms, (long long)ingest_progress.copy_ms,
            (long long)ingest_progress.publish_ms, (long long)ingest_progress.gin_ms);
    }
    lp_buf_fmt(out, ",\"attestations\":%llu,\"attestations_measured\":%s",
        (unsigned long long)ingest_progress.stats->attestations,
        ingest_progress.stats->attestations_measured ? "true" : "false");
    if (file) {
        lp_buf_cstr(out, ",\"file\":"); lp_json_cstr(out, file->path);
        lp_buf_fmt(out, ",\"file_bytes\":%llu,\"records\":%llu",
            (unsigned long long)file->bytes, (unsigned long long)file->records);
        if (file->has_file) { char id[33]; id_text(&file->file.id, id);
            lp_buf_cstr(out, ",\"file_id\":"); lp_json_cstr(out, id); }
        if (!strcmp(event, "quarantine-summary")) {
            uint64_t qrec = file->quarantined + file->quarantined_unknown;
            uint32_t qlim = file->source ? file->source->quarantine_ppm : 0u;
            double qppm = file->records ? ((double)qrec * 1e6 / (double)file->records) : 0.0;
            lp_buf_fmt(out,
                ",\"quarantined_records\":%llu,\"quarantined_parse\":%llu"
                ",\"quarantined_unknown_records\":%llu,\"quarantined_unknown_keys\":%llu"
                ",\"quarantine_ppm\":%.3f,\"quarantine_limit_ppm\":%u"
                ",\"quarantine_units\":\"records\",\"disposition\":\"admitted\"",
                (unsigned long long)qrec, (unsigned long long)file->quarantined,
                (unsigned long long)file->quarantined_unknown, (unsigned long long)file->quarantined_unknown_keys,
                qppm, qlim);
        }
    }
    if (source_id) { char id[33]; id_text(source_id, id);
        lp_buf_cstr(out, ",\"source_id\":"); lp_json_cstr(out, id); }
    if (message && *message) {
        lp_buf_cstr(out, ",\"message\":"); lp_json_cstr(out, message);
    }
    if (error && *error) {
        lp_buf_cstr(out, ",\"error\":"); lp_json_cstr(out, error);
    }
    lp_buf_cstr(out, "}\n"); if (ingest_progress.out) {
        fwrite(frame.b, 1, frame.n, ingest_progress.out);
        fflush(ingest_progress.out);
    }
    if (ingest_progress.journal && !ingest_progress.journal_failed) {
        lp_buf *batch = &ingest_progress.frames;
        lp_buf_cstr(batch, batch->n ? "," : "[");
        lp_buf_put(batch, frame.b, frame.n);
        /* Only the administrative feed is timed. Publication of evidence
         * never depends on a clock or on the number of receipt frames. */
        if (!file || batch->n >= (1u << 20) || elapsed_s - ingest_progress.last_write >= 1.0) {
            lp_buf_cstr(batch, "]");
            lp_buf_put(batch, "", 1);
            char err[512] = "";
            Args args = {0};
            arg_text(&args, (const char *)batch->b);
            arg_text(&args, ingest_progress.generation);
            PGresult *result = db_call_try(ingest_progress.journal, LP_SQL_INGEST_JOURNAL, &args, err, sizeof err);
            args_free(&args);
            if (!result || PQntuples(result) != 1) {
                fprintf(stderr, "ingest journal: cannot store run %s: %s\n",
                    ingest_progress.run_id, *err ? err : "run identity or state conflict");
                ingest_progress.journal_failed = 1;
            }
            PQclear(result);
            lp_buf_clear(batch);
            ingest_progress.last_write = elapsed_s;
        }
    }
    lp_buf_free(&frame);
}

static void progress_write(const char *event, File *file, const lp_id *source_id, const char *error) {
    progress_write_msg(event, file, source_id, error, NULL);
}

static void progress_set_phases(uint64_t comp_total, uint64_t comp_reused,
                                double t_dec, double t_rec, double t_dedup,
                                double t_copy, double t_publish, double t_gin) {
    ingest_progress.compositions_total = comp_total;
    ingest_progress.compositions_reused = comp_reused;
    ingest_progress.decompose_ms = t_dec > 0.0 ? (int64_t)(t_dec * 1000.0) : 0;
    ingest_progress.verify_ms    = t_rec > 0.0 ? (int64_t)(t_rec * 1000.0) : 0;
    ingest_progress.dedup_ms     = t_dedup > 0.0 ? (int64_t)(t_dedup * 1000.0) : 0;
    ingest_progress.copy_ms      = t_copy > 0.0 ? (int64_t)(t_copy * 1000.0) : 0;
    ingest_progress.publish_ms   = t_publish > 0.0 ? (int64_t)(t_publish * 1000.0) : 0;
    ingest_progress.gin_ms       = t_gin > 0.0 ? (int64_t)(t_gin * 1000.0) : 0;
    ingest_progress.has_phases   = 1;
}

static const char *ingest_cli_run_id = NULL;
static const char *ingest_cli_progress_path = NULL;
static int ingest_cli_no_journal = 0;
static void ingest_progress_set_cli(const char *run_id, const char *progress_path, int no_journal) {
    ingest_cli_run_id = (run_id && *run_id) ? run_id : NULL;
    ingest_cli_progress_path = (progress_path && *progress_path) ? progress_path : NULL;
    ingest_cli_no_journal = no_journal ? 1 : 0;
}

static int progress_open(File *files, int nfiles, LoadStats *stats, const uint64_t *sizes, int do_load,
                         PGconn **batch_pg, const char *conninfo, int is_overridden_db) {
    memset(&ingest_progress, 0, sizeof ingest_progress);
    const char *path = ingest_cli_progress_path ? ingest_cli_progress_path : getenv("LAPLACE_INGEST_PROGRESS_PATH");
    const Source *source = NULL;
    const Source *runtime_src = NULL;
    int all_same_src = 1;
    for (int i = 0; i < nfiles; ++i) {
        if (files[i].skipped) continue;
        if (!files[i].source) { all_same_src = 0; source = NULL; runtime_src = NULL; break; }
        if (files[i].source->runtime) {
            if (runtime_src && files[i].source != runtime_src) { all_same_src = 0; runtime_src = NULL; break; }
            runtime_src = files[i].source;
            source = NULL;
        } else {
            if (source && files[i].source != source) { all_same_src = 0; source = NULL; break; }
            source = files[i].source;
            runtime_src = NULL;
        }
    }
    (void)all_same_src;
    ingest_progress.started_at = now();
    ingest_progress.files = files;
    ingest_progress.nfiles = nfiles;
    ingest_progress.stats = stats;
    size_t slots = nfiles > 0 ? (size_t)nfiles : 1;
    ingest_progress.state = calloc(slots, 1);
    ingest_progress.reported = calloc(slots, sizeof *ingest_progress.reported);
    ingest_progress.file_sizes = calloc(slots, sizeof(uint64_t));
    ingest_progress.disk_sizes = calloc(slots, sizeof(uint64_t));
    ingest_progress.is_gz = calloc(slots, 1);
    if (!ingest_progress.state || !ingest_progress.reported || !ingest_progress.file_sizes ||
        !ingest_progress.disk_sizes || !ingest_progress.is_gz) {
        perror("ingest progress state");
        free(ingest_progress.state); free(ingest_progress.reported); free(ingest_progress.file_sizes);
        free(ingest_progress.disk_sizes); free(ingest_progress.is_gz);
        memset(&ingest_progress, 0, sizeof ingest_progress);
        return 1;
    }
    int unknown = 0, disk_unknown = 0;
    for (int i = 0; i < nfiles; i++) if (!files[i].skipped) {
        ingest_progress.total++;
        /* The scheduling budget estimates gzip expansion. It is not a byte count. */
        size_t length = strlen(files[i].path);
        int is_gz = (length > 3 && !strcmp(files[i].path + length - 3, ".gz"));
        ingest_progress.is_gz[i] = (unsigned char)is_gz;
        uint64_t dsz = 0;
        if (is_gz) {
            struct stat st_gz;
            if (!stat(files[i].path, &st_gz) && st_gz.st_size > 0) dsz = (uint64_t)st_gz.st_size;
        } else if (files[i].known) {
            dsz = files[i].bytes;
        } else if (sizes && sizes[i]) {
            dsz = sizes[i];
        }
        if (dsz > 0) {
            ingest_progress.disk_sizes[i] = dsz;
            ingest_progress.disk_total += dsz;
        } else {
            disk_unknown = 1;
        }
        if (files[i].known) {
            ingest_progress.file_sizes[i] = files[i].bytes;
            ingest_progress.bytes_total += files[i].bytes;
            ingest_progress.state[i] = 2;
            ingest_progress.done++;
            ingest_progress.bytes += files[i].bytes;
            ingest_progress.records_done += files[i].records;
            ingest_progress.disk_done += dsz;
            ingest_progress.reported[i] = (InputProgress){files[i].bytes,files[i].records,dsz};
        } else if (!sizes || !sizes[i] || is_gz) {
            unknown = 1;
        } else {
            ingest_progress.file_sizes[i] = sizes[i];
            ingest_progress.bytes_total += sizes[i];
        }
    }
    if (unknown) ingest_progress.bytes_total = 0;
    if (disk_unknown) ingest_progress.disk_total = 0;

    const char *kind = source ? "recipe" : runtime_src ? "witness" : "direct";
    const char *label = source ? source->name : runtime_src ? runtime_src->witness : "direct";
    if (!source && (!path || !*path) && (do_load <= 0 || ingest_cli_no_journal)) return 0;
    ingest_progress.run_kind = kind;
    ingest_progress.source = label;
    if (do_load > 0) {
        char err[512] = "";
        PGconn *pg = ingest_pg_ensure(batch_pg, conninfo);
        PGresult *r = db_call_try(pg, LP_SQL_INGEST_GENERATION, NULL, err, sizeof err);
        if (!r || PQntuples(r) != 1 || PQgetisnull(r,0,0) ||
            (size_t)PQgetlength(r,0,0) >= sizeof ingest_progress.generation) {
            fprintf(stderr, "ingest progress: cannot identify the target substrate: %s\n", err);
            PQclear(r);
            free(ingest_progress.state); free(ingest_progress.reported); free(ingest_progress.file_sizes);
            free(ingest_progress.disk_sizes); free(ingest_progress.is_gz);
            memset(&ingest_progress, 0, sizeof ingest_progress);
            return 1;
        }
        memcpy(ingest_progress.generation, col_str(r,0,0), (size_t)PQgetlength(r,0,0));
        PQclear(r);
    }
    const char *env_run = ingest_cli_run_id ? ingest_cli_run_id : getenv("LAPLACE_INGEST_RUN_ID");
    if (env_run && *env_run && strlen(env_run) < sizeof ingest_progress.run_id)
        snprintf(ingest_progress.run_id, sizeof ingest_progress.run_id, "%s", env_run);
    else
        progress_make_uuid(ingest_progress.run_id);

    const char *env_parent = getenv("LAPLACE_INGEST_PARENT_RUN_ID");
    if (env_parent && *env_parent && strlen(env_parent) < sizeof ingest_progress.parent_run_id)
        snprintf(ingest_progress.parent_run_id, sizeof ingest_progress.parent_run_id, "%s", env_parent);
    const char *env_trace = getenv("LAPLACE_INGEST_TRACE_ID");
    if (env_trace && *env_trace && strlen(env_trace) < sizeof ingest_progress.trace_id)
        snprintf(ingest_progress.trace_id, sizeof ingest_progress.trace_id, "%s", env_trace);

    ingest_progress.pid = (long)getpid();
#ifdef _WIN32
    const char *hn = getenv("COMPUTERNAME");
    snprintf(ingest_progress.host, sizeof ingest_progress.host, "%s", (hn && *hn) ? hn : "local");
#else
    if (gethostname(ingest_progress.host, sizeof ingest_progress.host - 1) != 0 || !ingest_progress.host[0]) {
        const char *hn = getenv("HOSTNAME");
        snprintf(ingest_progress.host, sizeof ingest_progress.host, "%s", (hn && *hn) ? hn : "local");
    }
    ingest_progress.host[sizeof ingest_progress.host - 1] = 0;
#endif

    if (path && *path) {
        ingest_progress.explicit_out = 1;
        char parent[4200];
        snprintf(parent, sizeof parent, "%s", path);
        char *sep = strrchr(parent, '/');
        char *bsep = strrchr(parent, '\\');
        if (bsep && (!sep || bsep > sep)) sep = bsep;
        if (sep && sep != parent) { *sep = 0; progress_mkdirs(parent); }
        ingest_progress.out = fopen(path, "ab");
        if (!ingest_progress.out) {
            perror("ingest progress");
            free(ingest_progress.state); free(ingest_progress.reported); free(ingest_progress.file_sizes);
            free(ingest_progress.disk_sizes); free(ingest_progress.is_gz);
            memset(&ingest_progress, 0, sizeof ingest_progress);
            return 1;
        }
    } else if (do_load > 0 && !ingest_cli_no_journal) {
        char err[512] = "";
        int configured = 0;
        ingest_progress.journal = db_connect_journal(conninfo, is_overridden_db, &configured, err, sizeof err);
        if (!ingest_progress.journal) {
            if (!configured) return 0;
            fprintf(stderr, "ingest: cannot connect to app journal: %s\n", err);
            free(ingest_progress.state); free(ingest_progress.reported); free(ingest_progress.file_sizes);
            free(ingest_progress.disk_sizes); free(ingest_progress.is_gz);
            memset(&ingest_progress, 0, sizeof ingest_progress);
            return 1;
        }
    } else return 0;

    progress_write("inventory", NULL, NULL, NULL);
    if (ingest_progress.journal_failed) {
        PQfinish(ingest_progress.journal); lp_buf_free(&ingest_progress.frames);
        free(ingest_progress.state); free(ingest_progress.reported); free(ingest_progress.file_sizes);
        free(ingest_progress.disk_sizes); free(ingest_progress.is_gz);
        memset(&ingest_progress, 0, sizeof ingest_progress); return 1;
    }
    for (int i = 0; i < nfiles; i++) if (!files[i].skipped && files[i].known)
        progress_write("file-known", &files[i], NULL, NULL);
    return 0;
}

static void progress_format_span(double seconds, char *buf, size_t cap) {
    if (!isfinite(seconds) || seconds < 0.0) {
        snprintf(buf, cap, "unknown");
        return;
    }
    if (seconds < 60.0) {
        snprintf(buf, cap, "%.1fs", seconds);
        return;
    }
    uint64_t total_s = (uint64_t)(seconds + 0.5);
    uint64_t hours = total_s / 3600u;
    uint64_t mins = (total_s % 3600u) / 60u;
    uint64_t secs = total_s % 60u;
    if (hours > 0) snprintf(buf, cap, "%lluh %02llum", (unsigned long long)hours, (unsigned long long)mins);
    else snprintf(buf, cap, "%llum %02llus", (unsigned long long)mins, (unsigned long long)secs);
}

static const char *progress_basename(const char *path) {
    if (!path) return "";
    const char *s = strrchr(path, '/');
    const char *b = strrchr(path, '\\');
    if (b && (!s || b > s)) s = b;
    return s ? s + 1 : path;
}

static void progress_log_window(uint64_t window_no) {
    if (!ingest_progress.files || !ingest_progress.stats || ingest_progress.explicit_out) return;
    double t = now();
    const char *verb = getenv("LAPLACE_INGEST_VERBOSE");
    int verbose = (verb && *verb && strcmp(verb, "0") != 0);
    if (!verbose && window_no > 1 && ingest_progress.last_window_log > 0.0 && (t - ingest_progress.last_window_log) < 15.0)
        return;
    ingest_progress.last_window_log = t;
    double elapsed_s = t - ingest_progress.started_at;
    char elapsed_buf[32], eta_buf[48];
    progress_format_span(elapsed_s, elapsed_buf, sizeof elapsed_buf);
    uint64_t prog_done = ingest_progress.bytes;
    uint64_t prog_total = ingest_progress.bytes_total;
    int using_disk = 0;
    if (!prog_total && ingest_progress.disk_total > 0) {
        prog_done = ingest_progress.disk_done;
        prog_total = ingest_progress.disk_total;
        using_disk = 1;
    }
    if (prog_total > 0) {
        if (prog_done >= prog_total) {
            snprintf(eta_buf, sizeof eta_buf, "finalizing");
        } else if (prog_done > 0 && elapsed_s > 0.0) {
            double rem_s = elapsed_s * ((double)(prog_total - prog_done) / (double)prog_done);
            progress_format_span(rem_s, eta_buf, sizeof eta_buf);
        } else {
            snprintf(eta_buf, sizeof eta_buf, "unknown");
        }
    } else {
        snprintf(eta_buf, sizeof eta_buf, "unknown");
    }
    char file_part[256] = "";
    const File *af = ingest_progress.active_file;
    if (af && af >= ingest_progress.files && af < ingest_progress.files + ingest_progress.nfiles) {
        ptrdiff_t idx = af - ingest_progress.files;
        uint64_t fsize = ingest_progress.file_sizes ? ingest_progress.file_sizes[idx] : 0;
        uint64_t dsize = ingest_progress.disk_sizes ? ingest_progress.disk_sizes[idx] : 0;
        uint64_t fdone = af->framed_bytes > af->bytes ? af->framed_bytes : af->bytes;
        const char *name = progress_basename(af->path);
        if (fsize > 0) {
            double fpct = fdone >= fsize ? 100.0 : (100.0 * (double)fdone / (double)fsize);
            snprintf(file_part, sizeof file_part, " | file %s %.1f/%.1f MB (%.1f%%, %llu records)",
                name, (double)fdone / 1e6, (double)fsize / 1e6, fpct, (unsigned long long)af->records);
        } else if (ingest_progress.is_gz && ingest_progress.is_gz[idx] && dsize > 0 && af->gz_bytes > 0) {
            uint64_t gdone = af->gz_bytes > dsize ? dsize : af->gz_bytes;
            double fpct = gdone >= dsize ? 100.0 : (100.0 * (double)gdone / (double)dsize);
            snprintf(file_part, sizeof file_part, " | file %s %.1f MB (%.1f%% of %.1f MB gz, %llu records)",
                name, (double)fdone / 1e6, fpct, (double)dsize / 1e6, (unsigned long long)af->records);
        } else {
            snprintf(file_part, sizeof file_part, " | file %s %.1f MB (%llu records)",
                name, (double)fdone / 1e6, (unsigned long long)af->records);
        }
    }
    if (ingest_progress.bytes_total > 0) {
        double spct = ingest_progress.bytes >= ingest_progress.bytes_total
            ? 100.0 : (100.0 * (double)ingest_progress.bytes / (double)ingest_progress.bytes_total);
        fprintf(stderr,
            "window %llu%s | source %.1f/%.1f MB (%.1f%%, %d/%d files) | committed %llu entities, %llu staged claims | elapsed %s, est remaining %s\n",
            (unsigned long long)window_no, file_part,
            (double)ingest_progress.bytes / 1e6, (double)ingest_progress.bytes_total / 1e6, spct,
            ingest_progress.done, ingest_progress.total,
            (unsigned long long)ingest_progress.stats->ent_rows,
            (unsigned long long)ingest_progress.stats->staged,
            elapsed_buf, eta_buf);
    } else if (using_disk) {
        double spct = prog_done >= prog_total ? 100.0 : (100.0 * (double)prog_done / (double)prog_total);
        fprintf(stderr,
            "window %llu%s | source %.1f MB (%.1f%% disk, %d/%d files) | committed %llu entities, %llu staged claims | elapsed %s, est remaining %s\n",
            (unsigned long long)window_no, file_part,
            (double)ingest_progress.bytes / 1e6, spct,
            ingest_progress.done, ingest_progress.total,
            (unsigned long long)ingest_progress.stats->ent_rows,
            (unsigned long long)ingest_progress.stats->staged,
            elapsed_buf, eta_buf);
    } else {
        fprintf(stderr,
            "window %llu%s | source %.1f MB (%d/%d files) | committed %llu entities, %llu staged claims | elapsed %s, est remaining %s\n",
            (unsigned long long)window_no, file_part,
            (double)ingest_progress.bytes / 1e6,
            ingest_progress.done, ingest_progress.total,
            (unsigned long long)ingest_progress.stats->ent_rows,
            (unsigned long long)ingest_progress.stats->staged,
            elapsed_buf, eta_buf);
    }
    fflush(stderr);
    if (ingest_progress.journal) {
        char msg[512];
        snprintf(msg, sizeof msg, "window %llu%s | source %.1f MB (%d/%d files) | committed %llu entities, %llu staged claims | elapsed %s, est remaining %s",
            (unsigned long long)window_no, file_part,
            (double)ingest_progress.bytes / 1e6,
            ingest_progress.done, ingest_progress.total,
            (unsigned long long)ingest_progress.stats->ent_rows,
            (unsigned long long)ingest_progress.stats->staged,
            elapsed_buf, eta_buf);
        #pragma omp critical(ingest_progress_write)
        {
            progress_write_msg("window", NULL, NULL, NULL, msg);
        }
    }
}

/* Count each byte once, even if a deferred file emits more than one frame
 * at the same offset or a later database flush reports the whole file. */
static void progress_input(File *file, uint64_t offset) {
    if (!ingest_progress.files || file < ingest_progress.files || file >= ingest_progress.files + ingest_progress.nfiles) return;
    /* Only sample the file whose reader is reporting. Other readers
     * can be mutating their counters concurrently. */
    size_t i=(size_t)(file-ingest_progress.files);
    InputProgress *prior=ingest_progress.reported+i;
    if (offset > prior->bytes) {
        ingest_progress.bytes += offset - prior->bytes;
        prior->bytes = offset;
    }
    if (file->records > prior->records) {
        ingest_progress.records_done += file->records - prior->records;
        prior->records = file->records;
    }
    uint64_t limit=ingest_progress.disk_sizes[i];
    uint64_t disk=ingest_progress.is_gz[i]?file->gz_bytes:offset;
    if (ingest_progress.state[i]==2 || (limit && disk>limit)) disk=limit;
    if (disk > prior->disk) {
        ingest_progress.disk_done += disk - prior->disk;
        prior->disk = disk;
    }
}

static void progress_track_file(File *file) {
    if (!ingest_progress.files || !file || file->skipped) return;
    if (file < ingest_progress.files || file >= ingest_progress.files + ingest_progress.nfiles) return;
    #pragma omp critical(ingest_progress_write)
    {
        ingest_progress.active_file = file;
        if (ingest_progress.state[file - ingest_progress.files] != 2)
            progress_input(file, file->framed_bytes > file->bytes ? file->framed_bytes : file->bytes);
    }
}

static void progress_file_known(File *file) {
    if (!ingest_progress.files || !file || file->skipped) return;
    #pragma omp critical(ingest_progress_write)
    {
        unsigned char *state = &ingest_progress.state[file - ingest_progress.files];
        if (*state != 2) {
            *state = 2;
            ingest_progress.done++;
            progress_input(file, file->bytes);
            if (ingest_progress.out || ingest_progress.journal)
                progress_write("file-known", file, NULL, NULL);
        }
    }
}

static void progress_file(const char *event, File *file) {
    if (!ingest_progress.files || !file || file->skipped) return;
    if (file->known) {
        if (!strcmp(event, "file-composed")) progress_file_known(file);
        return;
    }
    #pragma omp critical(ingest_progress_write)
    {
        unsigned char *state = &ingest_progress.state[file - ingest_progress.files];
        ingest_progress.active_file = file;
        if (!strcmp(event, "file-start")) {
            if (!*state) {
                *state = 1;
                if (ingest_progress.out || ingest_progress.journal)
                    progress_write(event, file, NULL, NULL);
            }
        } else if (!strcmp(event, "file-composed")) {
            /* A curated file can be fully read without producing content,
             * as with Unicode's comments-only NamedSequencesProv.txt. */
            if (*state != 2 && !file->partial) {
                *state = 2; ingest_progress.done++; progress_input(file, file->bytes);
                if (ingest_progress.out || ingest_progress.journal)
                    progress_write(event, file, NULL, NULL);
            }
        } else if (*state != 2) {
            progress_input(file, file->framed_bytes);
            if (ingest_progress.out || ingest_progress.journal)
                progress_write(event, file, NULL, NULL);
        }
    }
}

static void progress_phase(const char *event, const lp_id *source_id) {
    if (!ingest_progress.out && !ingest_progress.journal) return;
    progress_write(event, NULL, source_id, NULL);
}

static int progress_end(const char *event, const lp_id *source_id, const char *error) {
    int failed = 0;
    if (ingest_progress.out || ingest_progress.journal) {
        /* Compressed inputs do not have a known byte total at inventory time.
         * Once every input is closed the counter is the measured total. */
        if (!strcmp(event,"complete") && ingest_progress.done == ingest_progress.total)
            ingest_progress.bytes_total = ingest_progress.bytes;
        progress_write(event, NULL, source_id, error);
        failed = ingest_progress.journal_failed;
        if (ingest_progress.out) fclose(ingest_progress.out);
        if (ingest_progress.journal) PQfinish(ingest_progress.journal);
        lp_buf_free(&ingest_progress.frames);
    }
    free(ingest_progress.state); free(ingest_progress.reported); free(ingest_progress.file_sizes);
    free(ingest_progress.disk_sizes); free(ingest_progress.is_gz);
    memset(&ingest_progress, 0, sizeof ingest_progress);
    return failed;
}
