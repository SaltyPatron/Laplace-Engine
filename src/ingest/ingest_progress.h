/* Optional operational progress for a supervising application. Content,
 * identity and evidence remain owned by the ordinary ingestion pipeline. */
#include <math.h>
#include <stddef.h>
#include <time.h>
#include "laplace/json.h"

static struct {
    FILE *out;
    PGconn *journal;
    lp_buf frames;
    double last_write;
    int journal_failed;
    File *files;
    int nfiles;
    unsigned char *state;
    int total, done;
    int explicit_out;
    uint64_t bytes;
    uint64_t bytes_total;
    uint64_t disk_total;
    uint64_t *reported;
    uint64_t *file_sizes;
    uint64_t *disk_sizes;
    unsigned char *is_gz;
    const File *active_file;
    double started_at;
    LoadStats *stats;
    const char *source;
    char generation[sizeof("4294967295/4294967295/4294967295")];
    char run_id[64];
    char host[128];
    long pid;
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

static void progress_write(const char *event, File *file, const lp_id *source_id, const char *error) {
    if (!ingest_progress.out && !ingest_progress.journal) return;
    lp_buf frame = {0}; lp_buf *out = &frame;
    char ts[32];
    progress_iso_utc(ts);
    double elapsed_s = now() - ingest_progress.started_at;
    uint64_t elapsed_ms = elapsed_s > 0.0 ? (uint64_t)(elapsed_s * 1000.0) : 0;
    lp_buf_cstr(out, "{\"event\":"); lp_json_cstr(out, event);
    lp_buf_cstr(out, ",\"ts\":"); lp_json_cstr(out, ts);
    lp_buf_cstr(out, ",\"run_id\":"); lp_json_cstr(out, ingest_progress.run_id);
    lp_buf_fmt(out, ",\"pid\":%ld,\"host\":", ingest_progress.pid); lp_json_cstr(out, ingest_progress.host);
    if (ingest_progress.source) { lp_buf_cstr(out, ",\"source\":"); lp_json_cstr(out, ingest_progress.source); }
    if (!strcmp(event, "inventory")) {
        if (*ingest_progress.generation) {
            lp_buf_cstr(out, ",\"scope\":\"recipe\",\"substrate_generation\":");
            lp_json_cstr(out, ingest_progress.generation);
        } else lp_buf_cstr(out, ",\"scope\":\"input\"");
    }
    lp_buf_fmt(out, ",\"files_total\":%d,\"files_done\":%d,\"bytes_done\":%llu,\"bytes_total\":%llu,\"elapsed_ms\":%llu,\"entities\":%llu,\"physicalities\":%llu",
        ingest_progress.total, ingest_progress.done,
        (unsigned long long)ingest_progress.bytes,
        (unsigned long long)ingest_progress.bytes_total,
        (unsigned long long)elapsed_ms,
        (unsigned long long)ingest_progress.stats->ent_rows,
        (unsigned long long)ingest_progress.stats->phy_rows);
    lp_buf_fmt(out, ",\"presence_rounds\":%llu,\"presence_calls\":%llu,\"presence_ids\":%llu,\"cached_roots\":%llu,\"staged_observations\":%llu",
        (unsigned long long)ingest_progress.stats->rounds,
        (unsigned long long)ingest_progress.stats->presence_calls,
        (unsigned long long)ingest_progress.stats->checked,
        (unsigned long long)ingest_progress.stats->cached,
        (unsigned long long)ingest_progress.stats->staged);
    lp_buf_fmt(out, ",\"attestations\":%llu,\"attestations_measured\":%s",
        (unsigned long long)ingest_progress.stats->attestations,
        ingest_progress.stats->attestations_measured ? "true" : "false");
    if (file) {
        lp_buf_cstr(out, ",\"file\":"); lp_json_cstr(out, file->path);
        lp_buf_fmt(out, ",\"file_bytes\":%llu,\"records\":%llu",
            (unsigned long long)file->bytes, (unsigned long long)file->records);
        if (file->has_file) { char id[33]; id_text(&file->file.id, id);
            lp_buf_cstr(out, ",\"file_id\":"); lp_json_cstr(out, id); }
    }
    if (source_id) { char id[33]; id_text(source_id, id);
        lp_buf_cstr(out, ",\"source_id\":"); lp_json_cstr(out, id); }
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

static const char *ingest_cli_run_id = NULL;
static const char *ingest_cli_progress_path = NULL;
static void ingest_progress_set_cli(const char *run_id, const char *progress_path) {
    ingest_cli_run_id = (run_id && *run_id) ? run_id : NULL;
    ingest_cli_progress_path = (progress_path && *progress_path) ? progress_path : NULL;
}

static int progress_open(File *files, int nfiles, LoadStats *stats, const uint64_t *sizes, int do_load,
                         PGconn **batch_pg, const char *conninfo) {
    memset(&ingest_progress, 0, sizeof ingest_progress);
    const char *path = ingest_cli_progress_path ? ingest_cli_progress_path : getenv("LAPLACE_INGEST_PROGRESS_PATH");
    const Source *source = NULL;
    for (int i = 0; i < nfiles; ++i) {
        if (files[i].skipped) continue;
        if (!files[i].source || files[i].source->runtime || (source && files[i].source != source)) {
            source = NULL;
            break;
        }
        source = files[i].source;
    }
    ingest_progress.started_at = now();
    ingest_progress.files = files;
    ingest_progress.nfiles = nfiles;
    ingest_progress.stats = stats;
    size_t slots = nfiles > 0 ? (size_t)nfiles : 1;
    ingest_progress.state = calloc(slots, 1);
    ingest_progress.reported = calloc(slots, sizeof(uint64_t));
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
            ingest_progress.reported[i] = files[i].bytes;
        } else if (!sizes || !sizes[i] || is_gz) {
            unknown = 1;
        } else {
            ingest_progress.file_sizes[i] = sizes[i];
            ingest_progress.bytes_total += sizes[i];
        }
    }
    if (unknown) ingest_progress.bytes_total = 0;
    if (disk_unknown) ingest_progress.disk_total = 0;

    /* A direct input has no recipe-source identity. Never turn its path or
     * prompt into a source label. An explicit progress pipe is still usable. */
    if (!source && (!path || !*path)) return 0;
    if (source) ingest_progress.source = source->name;
    if (source && do_load > 0) {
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
    } else if (do_load > 0) {
        const char *app = os_config_var("LAPLACE_INGEST_APP_DATABASE");
        if (!app || !*app) app = os_config_var("LAPLACE_APP_DBNAME");
        if (!app || !*app) {
            fprintf(stderr, "ingest: no application journal database configured for this operator; no receipt will be recorded\n");
            fflush(stderr);
            return 0;
        }
        char err[512] = "";
        ingest_progress.journal = db_connect_admin(conninfo, app, NULL, 0, err, sizeof err);
        if (!ingest_progress.journal) {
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

static uint64_t progress_disk_done(void) {
    uint64_t sum = 0;
    for (int i = 0; i < ingest_progress.nfiles; i++) {
        const File *f = &ingest_progress.files[i];
        if (f->skipped) continue;
        uint64_t dsz = ingest_progress.disk_sizes ? ingest_progress.disk_sizes[i] : 0;
        if (ingest_progress.state[i] == 2) {
            sum += dsz;
        } else if (ingest_progress.is_gz && ingest_progress.is_gz[i]) {
            uint64_t cur = f->gz_bytes;
            if (dsz > 0 && cur > dsz) cur = dsz;
            sum += cur;
        } else {
            uint64_t cur = f->framed_bytes > f->bytes ? f->framed_bytes : f->bytes;
            if (dsz > 0 && cur > dsz) cur = dsz;
            sum += cur;
        }
    }
    return sum;
}

static void progress_log_window(uint64_t window_no) {
    if (!ingest_progress.files || !ingest_progress.stats || ingest_progress.explicit_out) return;
    double elapsed_s = now() - ingest_progress.started_at;
    char elapsed_buf[32], eta_buf[48];
    progress_format_span(elapsed_s, elapsed_buf, sizeof elapsed_buf);
    uint64_t prog_done = ingest_progress.bytes;
    uint64_t prog_total = ingest_progress.bytes_total;
    int using_disk = 0;
    if (!prog_total && ingest_progress.disk_total > 0) {
        prog_done = progress_disk_done();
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
}

/* Count each byte once, even if a deferred file emits more than one frame
 * at the same offset or a later database flush reports the whole file. */
static void progress_input(File *file, uint64_t offset) {
    if (!ingest_progress.files || file < ingest_progress.files || file >= ingest_progress.files + ingest_progress.nfiles) return;
    uint64_t *prior = &ingest_progress.reported[file - ingest_progress.files];
    if (offset > *prior) {
        ingest_progress.bytes += offset - *prior;
        *prior = offset;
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
