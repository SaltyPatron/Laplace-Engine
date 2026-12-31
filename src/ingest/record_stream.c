/* Source-level record scheduling and dependency barriers.
 * Semantic evaluation is delegated to the record worker API. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "record_stream_internal.h"
#include "record_diagnostics.h"
#include <omp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* What a file holds, in its order, as one composition. A few thousand parts are one path. More are factored into
 * blocks from the content alone (Storage: repeated blocks are factored from the content alone): a block ends after a
 * part whose own ID says so (one in BLOCK, by its bits), never at a count or a position, so the same parts always part
 * the same way, a part put in or taken out moves only its own block, and a run of parts that repeats is one block
 * wherever it stands. The blocks are composed the same way, level by level, until one holds them all: no path is
 * longer than a row can hold, and a file of millions of records is a tree of its own content. */
#define BLOCK 4096
/* A block holding records, or blocks that hold them, is said to hold them (LP_SAID_HOLDS): a walk down from a trunk
 * to what its records say goes through it, and past content that says nothing. A part standing alone in its block keeps
 * what it is said to be, and how. */
static int any_records(const Ref *r, size_t n){ for (size_t i = 0; i < n; i++) if (r[i].said == LP_SAID_RECORD || r[i].said == LP_SAID_HOLDS) return 1; return 0; }
static Ref block(Ref *r, size_t n){
    if (n == 1) { Ref x = r[0]; if (x.said != LP_SAID_TUPLE && x.said != LP_SAID_CLAIM && x.said != LP_SAID_RECORD && x.said != LP_SAID_HOLDS) x.said = 0; return x; }
    Ref x = compose(r, (uint32_t)n, ref_above(r, n)); x.said = any_records(r, n) ? LP_SAID_HOLDS : 0; return x;
}
static Ref blocks_of(Ref *r, size_t n){
    if (n == 1) return r[0];
    if (n <= BLOCK) return block(r, n);
    Ref *up = malloc(sizeof(Ref) * n); size_t m = 0, from = 0;
    for (size_t i = 0; i < n; i++) { uint64_t b; memcpy(&b, r[i].id.b + 8, 8);
        if ((b & (BLOCK - 1)) == 0 || i == n - 1) { up[m++] = block(r + from, i - from + 1); from = i + 1; } }
    Ref out = m == n ? block(r, n) : blocks_of(up, m); free(up); return out;
}

static RecordPipeline *source_pending;
static int source_active;
static int source_defer_reads;
static int source_defer_reads_used;
void say_source_begin(void){
    if (source_active || source_pending) { fputs("a semantic source session is already active\n", stderr); exit(2); }
    source_active = 1;
    __atomic_store_n(&source_defer_reads, 0, __ATOMIC_RELEASE);
    source_defer_reads_used = 0;
}
void say_source_defer_reads(int on){
    __atomic_store_n(&source_defer_reads, on ? 1 : 0, __ATOMIC_RELEASE);
    if (on) source_defer_reads_used = 1;
}

static void page_about(RecordPipeline *pipeline, const SRecords *records){
    if (!pipeline->say->has_about) return;
    uint8_t nchunks = records->chunk_count ? records->chunk_count : 1;
    for (uint8_t ci = 0; ci < nchunks && !pipeline->has_about && !pipeline->failed; ci++) {
        TSTree *chunk_tree = records->chunk_count ? records->chunks[ci] : records->tree;
        if (!chunk_tree) continue;
        SRecords view = *records;
        view.tree = NULL; view.file_layout = NULL; view.chunk_count = 0; view.chunk_index = 0; view.bridge_count = 0;
        view.started = view.done = view.failed = view.header_pending = view.descend = 0; view.ordinal = 0;
        view.cursor = lp_tls_cursor(ts_tree_root_node(chunk_tree));
        if (!view.cursor) { pipeline->failed = 1; return; }
        SRecord record;
        while (!pipeline->has_about && s_record_next(&view, &record)) {
            uint32_t length = record.range.end_byte - record.range.start_byte;
            if (!length || length >= 4096) continue;
            char text[4096]; memcpy(text, pipeline->source + record.range.start_byte, length); text[length] = 0;
            regmatch_t match[2];
            if (!regexec(&pipeline->say->about_re, text, 2, match, 0) && match[1].rm_so >= 0 && match[1].rm_eo > match[1].rm_so) {
                pipeline->about = string_ref((const uint8_t *)text + match[1].rm_so, (size_t)(match[1].rm_eo - match[1].rm_so));
                pipeline->has_about = 1;
            }
        }
        if (view.failed) pipeline->failed = 1;
        s_records_close(&view);
    }
    if(!pipeline->has_about && pipeline->say->about_file){pipeline->about=pipeline->stem;pipeline->has_about=1;}
}
static int has_cross_record_keys(const Say *s){
    if (s->nadmission) return 1;
    for (int i = 0; i < s->nkey; i++) if (!s->key[i].scope[0]) return 1;
    for (int i = 0; i < s->ndis; i++) {
        if (s->dis[i].what != D_REFER) continue;
        for (uint8_t j = 0; j < s->dis[i].ntargets; j++)
            if (!s->dis[i].targets[j].scope_key) return 1;
    }
    return 0;
}
static void read_record_window(RecordPipeline *pipeline, SRecords *records, uint64_t byte_at){
    int prof = os_config()->profile_ingest;
    double tp_next = 0, tp_collect = 0, tp_bind = 0, tp_dbind = 0, tp_exec = 0, tp_merge = 0, tp_dfin = 0;
    uint64_t n_recs = 0, n_wins = 0, n_bind_iters = 0;
    SRecord batch[RECORD_WINDOW];
    struct { SayScratch arena; PreparedRecord *record; uint32_t count; } prepared[MAX_RECORD_LANES] = {0};
    int cross_record = has_cross_record_keys(pipeline->say);
    int bind_keys = cross_record || records->stream != NULL;
    while (!pipeline->failed) {
        double t0 = prof ? now() : 0;
        uint32_t count = 0;
        while (count < RECORD_WINDOW && s_record_next(records, &batch[count])) {
            int boundary = batch[count].state != S_RECORD_VALUE; count++;
            if (boundary) break;
        }
        if (prof) { tp_next += now() - t0; n_recs += count; n_wins++; }
        if (records->failed) { pipeline->failed = 1; break; }
        if (!count) break;
        uint64_t total_bytes = 0;
        for (uint32_t i = 0; i < count; i++) {
            uint64_t b = batch[i].range.end_byte > batch[i].range.start_byte ? (uint64_t)(batch[i].range.end_byte - batch[i].range.start_byte) : 1u;
            total_bytes += b;
        }
        uint32_t lanes = total_bytes >= 65536u ? count : (count + RECORDS_PER_LANE - 1) / RECORDS_PER_LANE;
        if (lanes > pipeline->worker_count) lanes = pipeline->worker_count;
        if (lanes > MAX_RECORD_LANES) lanes = MAX_RECORD_LANES;
        if (lanes < 1) lanes = 1;
        uint32_t lane_bounds[MAX_RECORD_LANES + 1];
        lane_bounds[0] = 0;
        if (lanes == 1) {
            lane_bounds[1] = count;
        } else {
            uint64_t acc = 0;
            uint32_t cur = 0;
            for (uint32_t lane = 1; lane < lanes; lane++) {
                uint64_t target = (total_bytes * lane) / lanes;
                while (cur < count && acc < target) {
                    uint64_t b = batch[cur].range.end_byte > batch[cur].range.start_byte ? (uint64_t)(batch[cur].range.end_byte - batch[cur].range.start_byte) : 1u;
                    acc += b;
                    cur++;
                }
                lane_bounds[lane] = cur;
            }
            lane_bounds[lanes] = count;
        }
        const Layout *layout = records->layout;
        int use_tls = (lanes == 1);
        size_t tls_win_mark = use_tls ? scratch_mark() : 0;
        double t1 = prof ? now() : 0;
        #pragma omp taskloop if(lanes > 1) grainsize(1) shared(batch, prepared, lane_bounds)
        for (uint32_t lane = 0; lane < lanes; lane++) {
            const File *previous_file = table_reading_file(pipeline->file);
            const PairBinding *prev_pair = record_selection_pair(pipeline->pair.active ? &pipeline->pair : NULL);
            RecordWorker *worker = &pipeline->workers[lane]; reset_record_worker(pipeline, worker);
            uint32_t begin = lane_bounds[lane], end = lane_bounds[lane + 1];
            SayScratch previous = {0};
            if (bind_keys) {
                if (!use_tls) previous = scratch_enter(&prepared[lane].arena);
                prepared[lane].count = end - begin;
                prepared[lane].record = scratch_alloc((end - begin) * sizeof(PreparedRecord));
                memset(prepared[lane].record, 0, (end - begin) * sizeof(PreparedRecord));
            }
            for (uint32_t i = begin; i < end && !__atomic_load_n(&pipeline->failed, __ATOMIC_ACQUIRE); i++) {
                size_t mark = scratch_mark(); worker->bindings = (BindingMatrix){0};
                worker->kr.file = pipeline->file->order;
                worker->kr.at = pipeline->file->at + (records->stream ? batch[i].source_offset : byte_at + batch[i].range.start_byte);
                RecordCollector collector = {.sink=worker, .layout=layout, .ordinal=batch[i].ordinal, .captures=pipeline->captures,
                    .prepared=bind_keys ? &prepared[lane].record[i - begin] : NULL};
                if (collector.prepared) collector.prepared->reserve = batch[i].state == S_RECORD_RESERVE;
                int valid = s_cursor_record(layout, &batch[i], pipeline->source, pipeline->length, record_collect_fields, &collector);
                if (!bind_keys) scratch_restore(mark);
                if (!valid) {
                    fprintf(stderr, "\n  %s: %s record %llu at byte %llu does not satisfy its compiled recipe\n",
                            pipeline->recipe->name, pipeline->file->path,
                            (unsigned long long)batch[i].ordinal, (unsigned long long)worker->kr.at);
                    __atomic_store_n(&pipeline->failed, 1, __ATOMIC_RELEASE);
                }
            }
            if (bind_keys && !use_tls) scratch_leave(&prepared[lane].arena, previous);
            record_selection_pair(prev_pair);
            table_reading_file(previous_file);
        }
        if (prof) tp_collect += now() - t1;
        if (pipeline->failed) { if (use_tls) scratch_restore(tls_win_mark); break; }
        if (bind_keys) {
            /* Resolve declarations to a fixed point before producing claims.
             * The native table publishes only monotone improvements at a
             * fixed source rank, so cycles stop when no declaration changes.
             * This revisits compiled operands, never source bytes or ASTs. */
            uint64_t before;
            do {
                before = keys_revision();
                double tb = prof ? now() : 0;
                #pragma omp taskloop if(lanes > 1) grainsize(1) shared(prepared)
                for (uint32_t lane = 0; lane < lanes; lane++) {
                    const File *previous_file = table_reading_file(pipeline->file);
                    const PairBinding *prev_pair = record_selection_pair(pipeline->pair.active ? &pipeline->pair : NULL);
                    RecordWorker *worker = &pipeline->workers[lane]; reset_record_worker(pipeline, worker);
                    SayScratch previous = use_tls ? (SayScratch){0} : scratch_enter(&prepared[lane].arena);
                    for (uint32_t i = 0; i < prepared[lane].count; i++)
                        if (prepared[lane].record[i].record.count) record_bind_declarations(worker, &prepared[lane].record[i]);
                    if (!use_tls) scratch_leave(&prepared[lane].arena, previous);
                    record_selection_pair(prev_pair);
                    table_reading_file(previous_file);
                }
                if (prof) { tp_bind += now() - tb; n_bind_iters++; tb = now(); }
                deferred_bind(pipeline, 0);
                if (prof) tp_dbind += now() - tb;
            } while (keys_revision() != before);
            /* All declarations in this bounded window are now published.
             * Evaluate the compiled operands after that dependency barrier;
             * the source bytes and each native AST were visited only once. */
            double te = prof ? now() : 0;
            int defer_now = cross_record && __atomic_load_n(&source_defer_reads, __ATOMIC_ACQUIRE);
            #pragma omp taskloop if(lanes > 1) grainsize(1) shared(prepared)
            for (uint32_t lane = 0; lane < lanes; lane++) {
                const File *previous_file = table_reading_file(pipeline->file);
                const PairBinding *prev_pair = record_selection_pair(pipeline->pair.active ? &pipeline->pair : NULL);
                RecordWorker *worker = &pipeline->workers[lane]; reset_record_worker(pipeline, worker);
                RecordWorker *evaluation = &pipeline->evaluators[lane];
                SayScratch previous = use_tls ? (SayScratch){0} : scratch_enter(&prepared[lane].arena);
                for (uint32_t i = 0; i < prepared[lane].count; i++) {
                    PreparedRecord *record = &prepared[lane].record[i];
                    if (!record->record.count || record->reserve || pipeline->key_gaps || defer_now) continue;
                    reset_record_worker(pipeline, evaluation); evaluation->defer_missing = (uint8_t)cross_record;
                    evaluation->kr = record->rank; evaluation->bindings = record->bindings;
                    record_execute(evaluation, &record->record, 0, record->ordinal, 0);
                    record->ready = evaluation->blocked == 0;
                    record->things_at = worker->things.n; record->meta_at = worker->meta.n;
                    if (record->ready) record_merge(worker, evaluation);
                    record->things_count = worker->things.n - record->things_at;
                    record->meta_count = worker->meta.n - record->meta_at;
                    record_prepared_clear(record);
                }
                if (!use_tls) scratch_leave(&prepared[lane].arena, previous);
                record_selection_pair(prev_pair);
                table_reading_file(previous_file);
            }
            if (prof) tp_exec += now() - te;
        }
        /* The taskgroup has joined: append complete lane results in source
         * order before reusing their arenas for the next bounded window. */
        double tm = prof ? now() : 0;
        const PairBinding *window_pair = record_selection_pair(pipeline->pair.active ? &pipeline->pair : NULL);
        for (uint32_t lane = 0; lane < lanes; lane++) {
            RecordWorker *worker = &pipeline->workers[lane];
            if (bind_keys) {
                DeferredRecords *deferred = &pipeline->deferred;
                uint32_t begin = lane_bounds[lane];
                for (uint32_t i = 0; i < prepared[lane].count; i++) {
                    PreparedRecord *record = &prepared[lane].record[i];
                    const SRecord *framed = &batch[begin + i];
                    if (framed->state == S_RECORD_RESERVE) {
                        DeferredJob *job = deferred_job(deferred); *framed->continuation = job;
                        job->key_gap = record_has_unbound_key(pipeline->say, record);
                        pipeline->key_gaps += job->key_gap; continue;
                    }
                    const Ref *things = record->things_count ? worker->things.c + record->things_at : NULL;
                    const Ref *metadata = record->meta_count ? worker->meta.c + record->meta_at : NULL;
                    DeferredJob *reserved = framed->state == S_RECORD_COMPLETE ? *framed->continuation : NULL;
                    if (framed->state == S_RECORD_COMPLETE && !reserved) { fputs("scope header has no reserved source position\n", stderr); exit(2); }
                    if (reserved && reserved->key_gap) { pipeline->key_gaps--; reserved->key_gap = 0; }
                    if (!record->ready) {
                        DeferredJob *job = reserved ? reserved : deferred_job(deferred);
                        if (job->operands < 0) deferred->waiting++;
                        job->operands = journal_operands(deferred, record); job->tried = keys_revision();
                    } else if (reserved || deferred->first) {
                        DeferredJob *job = reserved ? reserved : deferred_job(deferred);
                        journal_products(deferred, job, things, record->things_count, metadata, record->meta_count);
                    } else {
                        for (size_t n = 0; n < record->things_count; n++) record_refs_push(&pipeline->result->things, &things[n]);
                        for (size_t n = 0; n < record->meta_count; n++) record_refs_push(&pipeline->result->meta, &metadata[n]);
                    }
                }
                worker->things.n = worker->meta.n = 0;
            }
            record_merge(pipeline->result, worker);
        }
        record_selection_pair(window_pair);
        if (prof) { tp_merge += now() - tm; tm = now(); }
        if (bind_keys && !(cross_record && __atomic_load_n(&source_defer_reads, __ATOMIC_ACQUIRE))) deferred_finish(pipeline, 0);
        if (prof) tp_dfin += now() - tm;
        if (use_tls) scratch_restore(tls_win_mark);
        for (uint32_t lane = 0; lane < MAX_RECORD_LANES; lane++) prepared[lane].arena.used = prepared[lane].arena.stack_used = 0;
    }
    if (prof) fprintf(stderr, "[PROF] window recs=%llu wins=%llu biters=%llu next=%.3fs collect=%.3fs bind=%.3fs dbind=%.3fs exec=%.3fs merge=%.3fs dfin=%.3fs\n",
                      (unsigned long long)n_recs, (unsigned long long)n_wins, (unsigned long long)n_bind_iters,
                      tp_next, tp_collect, tp_bind, tp_dbind, tp_exec, tp_merge, tp_dfin);
    for (uint32_t lane = 0; lane < MAX_RECORD_LANES; lane++) arena_release(&prepared[lane].arena);
}

typedef struct { const uint8_t *bytes; size_t length, at; } MemoryInput;
static size_t memory_input_read(void *context, uint8_t *out, size_t capacity){
    MemoryInput *input = context; size_t n = input->length - input->at;
    if (n > capacity) n = capacity;
    if (n) memcpy(out, input->bytes + input->at, n);
    input->at += n; return n;
}
static int input_fill(const SInput *input, lp_buf *buffer, size_t target, size_t quantum, int *ended){
    /* Ramp read allocations from 64 KiB up to quantum so thousands of small
     * XML/TSV files (PropBank, FrameNet) stay in user heap instead of issuing
     * a 32 MiB OS VirtualAlloc/VirtualFree per 4 KiB file. */
    size_t step = buffer->n ? quantum : (size_t)(64u << 10);
    if (step > quantum) step = quantum;
    while (!*ended && buffer->n < target) {
        size_t room = target - buffer->n; if (room > step) room = step;
        size_t before = buffer->n; uint8_t *out = lp_buf_room(buffer, room);
        size_t n = input->read(input->context, out, room);
        if (n > room) { fputs("record input exceeded its supplied buffer\n", stderr); return 0; }
        buffer->n = before + n;
        if (input->error && input->error(input->context)) return 0;
        if (!n) *ended = 1;
        else if (step < quantum) { step *= 2; if (step > quantum) step = quantum; }
    }
    return 1;
}
int say_record_streamable(const Recipe *recipe){
    const Say *say = recipe ? recipe->say : NULL;
    return say && !recipe->retain_syntax && say->lay.g.compiled && !say->has_about && (say->lay.g.scope_count ||
        ((say->lay.g.record_count || say->lay.g.record_children) && !say->lay.g.record_name_count &&
         (!say->lay.g.has_context || say->lay.g.context_stream)));
}
int say_input_compiled(const Recipe *recipe){
    const Say *say = recipe ? recipe->say : NULL;
    return say && say->lay.g.compiled;
}
size_t lp_record_window_bytes(void){
    const os_config_t *cfg = os_config();
    uint64_t bytes = cfg->record_window_bytes;
    const char *override = getenv("LAPLACE_RECORD_WINDOW_BYTES");
    if (!(cfg->explicit_config && bytes) && override && *override) {
        char *end;
        bytes = strtoull(override, &end, 10);
        if (*end || *override == '-' || !bytes) bytes = UINT64_MAX;
    }
    if (!bytes) {
        /* A streaming reader frames records into one shared buffer and parses
         * them in parallel across threads; never divide by core count (which
         * shrank a 32-thread CPU to a 1 MiB framing slice). */
        bytes = UINT64_C(32) << 20;
        if (cfg->stream_budget_bytes && bytes > cfg->stream_budget_bytes)
            bytes = cfg->stream_budget_bytes;
    }
    if (!bytes || bytes > UINT32_MAX) {
        fputs("record window must be in 1..UINT32_MAX bytes\n",stderr);
        exit(2);
    }
    return (size_t)bytes;
}

static void read_records(RecordPipeline *pipeline){
    const uint8_t *original_source = pipeline->source; size_t original_length = pipeline->length;
    MemoryInput memory = {.bytes=original_source, .length=original_length};
    SInput memory_input = {.context=&memory, .read=memory_input_read};
    const SInput *input = pipeline->input ? pipeline->input : &memory_input;
    Layout *layout = malloc(sizeof *layout);
    if (!layout) { perror("record window layout"); pipeline->failed = 1; return; }
    pipeline->evaluators = calloc(pipeline->worker_count, sizeof *pipeline->evaluators);
    if (!pipeline->evaluators) { perror("record evaluators"); free(layout); pipeline->failed = 1; return; }
    *layout = pipeline->say->lay;
    layout->g.retain_syntax = pipeline->recipe->retain_syntax && !pipeline->result->hw;
    int independent = say_record_streamable(pipeline->recipe), ended = 0;
    const uint8_t *view = input->view;
    size_t view_length = input->length;
    if (!pipeline->input && !independent) {
        view = original_source;
        view_length = original_length;
    }
    if (view && (independent || view_length > UINT32_MAX)) {
        file_read_failed(pipeline->file, independent ? "record stream requires a reader" :
                         "whole document exceeds the grammar's 32-bit byte range");
        pipeline->failed = 1;
    }
    SArrayStream *array = NULL;
    if (layout->g.array_member[0] && !independent) {
        file_read_failed(pipeline->file, "array records require independent streaming");
        pipeline->failed = 1;
    }
    SScopeStream *scopes = independent && layout->g.scope_count ? s_scope_stream_open(layout) : NULL;
    SContextStream *context = independent && !scopes && layout->g.has_context ? s_context_stream_open() : NULL;
    if (independent && layout->g.scope_count && !scopes) { fputs("cannot create packaging scope stream\n", stderr); pipeline->failed = 1; }
    if (independent && !scopes && layout->g.has_context && !context) { fputs("cannot create packaging header stream\n", stderr); pipeline->failed = 1; }
    const size_t quantum = lp_record_window_bytes();
    uint64_t ordinal = 0, source_row = 0, byte_at = 0;
    size_t header_mark = 0; int has_header = 0, first = 1;
    SayScratch headers = {0}; lp_buf buffer = {0};
    if (view) {
        ended = 1;
        if (pipeline->input && !pipeline->recipe->retain_syntax && view_length >= 3 &&
            !memcmp(view,"\xef\xbb\xbf",3)) {
            view += 3; view_length -= 3; byte_at = 3;
        }
    }
    int rprof = os_config()->profile_ingest;
    double rt_fill = 0, rt_parse = 0, rt_win = 0, rt_eof_dfin = 0;
    do {
        if (pipeline->failed) break;
        size_t target = independent ? quantum : UINT32_MAX;
        if (scopes && buffer.n >= target) {
            if (buffer.n > UINT32_MAX - quantum) { pipeline->failed = 1; break; }
            target = buffer.n + quantum;
        }
        if (first && target < 3) target = 3;
        double tf0 = rprof ? now() : 0;
        if (!view && !input_fill(input, &buffer, target, quantum, &ended)) { pipeline->failed = 1; break; }
        if (!independent && !ended) {
            uint8_t extra;
            if (input->read(input->context,&extra,1) || (input->error && input->error(input->context))) {
                file_read_failed(pipeline->file,"whole document read failed or exceeds the grammar's 32-bit byte range");
                pipeline->failed = 1; break;
            }
            ended = 1;
        }
        if (rprof) rt_fill += now() - tf0;
        if (!pipeline->recipe->retain_syntax && first && pipeline->input && buffer.n >= 3 && buffer.b[0] == 0xef && buffer.b[1] == 0xbb && buffer.b[2] == 0xbf) {
            memmove(buffer.b, buffer.b + 3, buffer.n - 3); buffer.n -= 3; byte_at = 3;
        }
        first = 0; size_t consumed = 0; SRecords records; int status;
        layout->source_row = source_row;
        double tp0 = rprof ? now() : 0;
        for (;;) {
            status = layout->g.array_member[0] ?
                s_array_window(&array,&records,layout,buffer.b,buffer.n,ended,&consumed) :
                scopes ? s_scope_stream_window(&records, scopes, layout, buffer.b, buffer.n, byte_at, ended) :
                independent ? s_records_context_window(&records, layout, buffer.b, buffer.n, ended, &consumed, &headers, context) :
                s_records_open(&records, layout, view ? view : buffer.b, view ? view_length : buffer.n);
            if (status || ended) break;
            if (buffer.n > UINT32_MAX - quantum) { status = -1; break; }
            if (!input_fill(input, &buffer, buffer.n + quantum, quantum, &ended)) { status = -1; break; }
        }
        if (rprof) rt_parse += now() - tp0;
        if (status <= 0) {
            fprintf(stderr, "\n  %s: %s does not parse completely with its compiled packaging grammar at byte %llu\n",
                    pipeline->recipe->name, pipeline->file->path, (unsigned long long)byte_at);
            file_read_failed(pipeline->file, "compiled packaging grammar rejected input");
            pipeline->failed = 1; break;
        }
        const uint8_t *bytes = view ? view : buffer.b;
        size_t length = view ? view_length : buffer.n;
        if (!independent) consumed = length;
        if (layout->g.retain_syntax) pipeline->captures = lp_strmap_sized(sizeof(Ref));
        if (layout->g.retain_syntax &&
            !file_retain_syntax(pipeline->file, records.tree, bytes, length, layout, pipeline->captures)) {
            fprintf(stderr, "%s: lossless syntax verification failed\n", pipeline->file->path);
            lp_strmap_free(pipeline->captures); pipeline->captures = NULL;
            s_records_close(&records); pipeline->failed = 1; break;
        }
        pipeline->source = bytes; pipeline->length = length;
        records.ordinal = ordinal; page_about(pipeline, &records);
        double tw0 = rprof ? now() : 0;
        int tiny_window = ended && consumed == length && length < (64u << 10);
        if (omp_in_parallel() || pipeline->worker_count <= 1 || tiny_window) {
            uint32_t saved_workers = pipeline->worker_count;
            if (tiny_window && !omp_in_parallel()) pipeline->worker_count = 1;
            read_record_window(pipeline, &records, byte_at);
            pipeline->worker_count = saved_workers;
        } else {
            #pragma omp parallel
            {
                #pragma omp single
                read_record_window(pipeline, &records, byte_at);
            }
        }
        if (pipeline->captures) { lp_strmap_free(pipeline->captures); pipeline->captures = NULL; }
        if (rprof) rt_win += now() - tw0;
        ordinal = records.ordinal;
        /* Report framed records read, independently of the persistence window.
         * A large file can be making progress before its first rows commit. */
        pipeline->file->records = ordinal;
        if (scopes) consumed = s_scope_stream_consumed(&records);
        pipeline->file->framed_bytes = byte_at + consumed;
        if (records.file_layout) {
            Layout *next = records.file_layout; records.file_layout = NULL;
            if (!has_header) { header_mark = records.header_mark; has_header = 1; }
            free(layout); layout = next;
        }
        if (layout->ntier) { layout->tier[0].header = 0; layout->tier[0].skip = 0; }
        if (!pipeline->failed && !s_context_stream_commit(context, records.last_context)) {
            fputs("cannot retain active packaging headers\n", stderr); pipeline->failed = 1;
        }
        s_records_close(&records);
        double td0 = rprof ? now() : 0;
        if (!pipeline->failed && ended && consumed == length &&
            !__atomic_load_n(&source_defer_reads, __ATOMIC_ACQUIRE))
            deferred_finish(pipeline, !source_active || !has_cross_record_keys(pipeline->say) || pipeline->result->hw != NULL);
        if (rprof) rt_eof_dfin += now() - td0;
        if (pipeline->file->emit && !pipeline->failed) {
            RecordWorker *result = pipeline->result;
            if (pipeline->file->emit(pipeline->file->emit_context, result->things.c, result->things.n,
                    result->meta.c, result->meta.n, &result->ev)) pipeline->failed = 1;
            result->things.n = result->meta.n = result->ev.n = 0;
        }
        if (ended && consumed == length) break;
        for (size_t i = 0; i < consumed; i++) source_row += buffer.b[i] == '\n';
        byte_at += consumed;
        memmove(buffer.b, buffer.b + consumed, buffer.n - consumed); buffer.n -= consumed;
        if (pipeline->failed || (ended && !buffer.n)) break;
    } while (1);
    if (rprof) fprintf(stderr, "[PROF] read_records fill=%.3fs parse=%.3fs window=%.3fs eof_dfin=%.3fs\n",
                       rt_fill, rt_parse, rt_win, rt_eof_dfin);
    if (has_header && !independent) scratch_restore(header_mark);
    if (!pipeline->failed && pipeline->deferred.first && (!source_active || pipeline->result->hw)) {
        fputs("deferred records reached file closure before they were finalized\n", stderr); exit(2);
    }
    if (pipeline->failed || !pipeline->deferred.first) deferred_close(&pipeline->deferred);
    record_workers_free(pipeline->evaluators, pipeline->worker_count); pipeline->evaluators = NULL;
    s_array_close(array);
    s_scope_stream_close(scopes); s_context_stream_close(context); arena_release(&headers); lp_buf_free(&buffer); free(layout);
    pipeline->source = original_source; pipeline->length = original_length;
}

static void finish_laid(RecordPipeline *pipeline){
    const Recipe *r = pipeline->recipe; File *f = pipeline->file; const Say *sy = pipeline->say;
    RecordWorker *part = pipeline->result; size_t nc = 1; Hw *hw = part[0].hw;
    Refs things = {0}, meta = {0}; uint64_t open = 0;
    if (!f->ev.n && nc == 1 && part[0].ev.n) {
        f->ev = part[0].ev;
        part[0].ev = (Events){0};
    } else {
        for (size_t i = 0; i < nc; i++)
            for (uint64_t j = 0; j < part[i].ev.n; j++) ev_push(&f->ev, &part[i].ev.e[j]);
    }
    int can_quarantine = f->source && f->source->quarantine_ppm > 0;
    for (size_t i = 0; i < nc; i++) {
        for (size_t j = 0; j < part[i].things.n; j++) record_refs_push(&things, &part[i].things.c[j]);
        for (size_t j = 0; j < part[i].meta.n; j++) record_refs_push(&meta, &part[i].meta.c[j]);
        open += part[i].open[0]; record_collect_diagnostics_ex(r->name, &part[i], can_quarantine);
        if (can_quarantine) {
            f->quarantined_unknown += part[i].unknown_records ? part[i].unknown_records : part[i].unknown;
            f->quarantined_unknown_keys += part[i].unknown;
            if (part[i].obl_more) f->invalid = 1;
        }
        else if (part[i].unknown || part[i].obl_more) f->invalid = 1;
        for(int j=0;j<part[i].nobl;j++)if(part[i].obl[j].what=='o' && part[i].obl[j].count)f->invalid=1;
    }
    if (open) { fprintf(stderr, "\n  %s: %llu named parts of %s have no disposition in the recipe: they are left open, not read:", r->name, (unsigned long long)open, f->path);
        lp_strmap *seen=NULL;
        for (size_t i=0;i<nc;i++) record_merge_open_names(&seen,&part[i]);
        if (seen) {
            for (size_t i=0;i<lp_strmap_count(seen);i++) fprintf(stderr," %s",lp_strmap_key(seen,i,NULL));
            lp_strmap_free(seen);
        }
        fputc('\n', stderr); f->incomplete += open; }
    { uint64_t unk = 0; for (size_t i = 0; i < nc; i++) unk += part[i].unknown;
      if (unk) { fprintf(stderr, "\n  %s: %llu keys in %s name a type no list of the highway holds, and say nothing; for instance:", r->name, (unsigned long long)unk, f->path);
          for (size_t i = 0, shown = 0; i < nc && shown < 3; i++) for (int j = 0; j < part[i].nunk && shown < 3; j++, shown++) fprintf(stderr, " [%s]", part[i].unknm[j]); fputc('\n', stderr); } }
    if (part[0].excluded) fprintf(stderr,"\n  %s: declared reference-domain exclusions: %llu records in %s\n",r->name,(unsigned long long)part[0].excluded,f->path);
    if (!f->partial && f->quarantined_unknown) {
        if (file_quarantine_allowed(f, f->quarantined + f->quarantined_unknown)) {
            record_quarantine_commit(f->quarantined_unknown, 1);
        } else {
            record_quarantine_commit(f->quarantined_unknown_keys ? f->quarantined_unknown_keys : f->quarantined_unknown, 0);
            f->invalid = 1;
            f->quarantined_unknown = 0;
            f->quarantined_unknown_keys = 0;
        }
    }
    if (f->emit) { file_stream_finish(f); free(things.c); free(meta.c); record_workers_free(part, nc); free(pipeline); return; }
    if (hw) {                                                                /* for the highway: what the file says of its types, in the file's order */
        for (size_t i = 0; i < nc; i++) { for (size_t j = 0; j < part[i].nhr; j++) { HwRec *x = &part[i].hr[j]; const HwLine *h = &sy->hw[x->line];
                if (x->what == 1) hw_type(hw, h->a.list, h->say, x->thing);
                else if (x->what == 2) hw_key(hw, h->a.list, x->thing, x->a);
                else if (x->what == 3) hw_alias(hw, h->a.list, x->a, x->b);
                else hw_edge(hw, h->a.list, x->a, h->b.list, x->b);
            }
        }
        free(things.c); free(meta.c); record_workers_free(part, nc); free(pipeline); return; }
    /* the trunk: [metadata, content]. The metadata tree: the file's name, and what its parts say of the file itself.
     * The content tree: the things of its outermost tier, in the file's order. */
    /* A file read a stretch at a time gathers what each stretch held, and its trunk is made when the last is read. */
    f->laid = 1; f->has_file = 0;
    { uint64_t need = f->nsaid + things.n + meta.n; if (need > f->csaid) { f->csaid = need * 2 + 1024; f->said = xrealloc(f->said, f->csaid * sizeof(Ref)); }
      for (size_t j = 0; j < meta.n; j++) { Ref x = meta.c[j]; x.said = LP_SAID_METADATA; f->said[f->nsaid++] = x; }
      for (size_t j = 0; j < things.n; j++) { Ref x = things.c[j]; if (x.said == LP_SAID_METADATA) x.said = 0; f->said[f->nsaid++] = x; } }
    if (f->partial) { free(things.c); free(meta.c); record_workers_free(part, nc); free(pipeline); return; }
    things.n = meta.n = 0;
    for (uint64_t j = 0; j < f->nsaid; j++) { Ref x = f->said[j]; if (x.said == LP_SAID_METADATA) { x.said = LP_SAID_TUPLE; record_refs_push(&meta, &x); } else record_refs_push(&things, &x); }
    free(f->said); f->said = NULL; f->nsaid = f->csaid = 0;
    Ref *m = malloc(sizeof(Ref) * (meta.n + 2)); size_t nr = (size_t)file_os(r, f, m);
    if (f->has_packaging && f->bytes) m[nr++] = file_packaging(f);
    memcpy(m + nr, meta.c, sizeof(Ref) * meta.n);
    size_t nm = nr + meta.n; Ref metadata; memset(&metadata, 0, sizeof metadata); if (nm) metadata = blocks_of(m, nm); free(m);
    if (things.n) { Ref content = blocks_of(things.c, things.n); if (content.said != LP_SAID_HOLDS && content.said != LP_SAID_RECORD) content.said = 0;     /* what holds records says so in the file's path */
        if (nm && !f->incomplete && !f->invalid) { Ref two[2] = { said_metadata(metadata), content }; f->file = compose(two, 2, ref_above(two, 2)); } else if(!nm) f->file = content;
        if (nm) { f->file.said = 0; f->file.outcome = 0; f->file.position = 0; f->file.spare = 0; }   /* a file with no metadata is its content: it says in its source's trunk what its content is (records, or a record) */
        f->has_file = !f->incomplete && !f->invalid; f->trunk = content; }
    else if (f->ev.n && nm) { Ref two[1] = { said_metadata(metadata) }; f->file = two[0]; f->file.said = 0; f->has_file = 0; }
    free(things.c); free(meta.c); record_workers_free(part, nc); free(pipeline);
}
static void read_laid(const Recipe *r, File *f, const uint8_t *src, size_t n, Hw *hw, const SInput *input){
    /* The compiled recipe is immutable. File-specific headers and lexical
     * operands already have owned storage; no per-file recipe copy is needed. */
    const Say *sy = r->say;
    if (!sy->lay.g.compiled || sy->lay.g.unresolved) {
        fprintf(stderr, "%s: semantic grammar was not compiled before record execution\n", r->name);
        file_read_failed(f,"uncompiled semantic grammar"); return;
    }
    const char *base = strrchr(f->path, '/'); base = base ? base + 1 : f->path;
    size_t bl = strlen(base); if (bl > 3 && !strcmp(base + bl - 3, ".gz")) bl -= 3;
    const char *sb = base;
    if (sy->stemfrom) { const char *from = NULL; for (const char *c = base; c < base + bl; c++) if (*c == sy->stemfrom) from = c; if (from) sb = from + 1; }
    const char *dot = memchr(sb, sy->stem ? sy->stem : '.', (size_t)(base + bl - sb));
    Ref fname = string_ref((const uint8_t *)base, bl), fstem = string_ref((const uint8_t *)sb, dot ? (size_t)(dot - sb) : (size_t)(base + bl - sb));
    int needs_scope=sy->file_qualifiers;
    /* The file's name and its stem are content only where the recipe says something by them (a thing within-file,
     * {file}, about from the file's name). A recipe that says nothing by the name keeps no node of it: pinned, it
     * was recorded under nothing, an entity for every name a file was ever read under. */
    int names_file=sy->about_file;
    for (int i=0; i<sy->nthing && !names_file; i++) names_file=sy->thing[i].infile;
    for (int i=0; i<sy->npair && !names_file; i++) for (int z=0; z<sy->pair[i].n && !names_file; z++) names_file=!strcmp(sy->pair[i].name[z],"{file}");
    for (int i=0; i<sy->nrel && !names_file; i++) names_file=!strcmp(sy->rel[i].rel,"{file}");
    Ref file_scope={0};
    if (needs_scope) {
        const char *relative=f->path;
        if (f->source && f->source->found[0]) {
            size_t root=strlen(f->source->found);
            if (!strncmp(relative,f->source->found,root) && (relative[root]=='/' || relative[root]=='\\')) relative+=root+1;
        }
        file_scope=string_ref((const uint8_t *)relative,strlen(relative));
    }
    if (f->emit) {
        if (names_file) { table_pin(&fname.id); table_pin(&fstem.id); } table_pin(&f->witness.id);
        if (needs_scope) table_pin(&file_scope.id);
        if (f->has_lineage) table_pin(&f->lineage.id);
    }
    /* Streaming files stay outside an outer OpenMP region so emit/load can open
     * its own parallel loops, while read_records opens a parallel region only
     * for non-trivial windows (>= 64 KiB) so thousands of tiny files avoid
     * spawning/barriering a 32-thread team per 4 KiB file. */
    /* A borrowed reader has a thread-local DAG. Concurrent interactive
     * requests parallelize across lanes, never into the ingest table. */
    uint32_t workers = (file_table || omp_in_parallel() || (!input && n < (64u << 10))) ? 1u : (uint32_t)omp_get_max_threads();
    if (!workers) workers = 1;
    if (workers > MAX_RECORD_LANES) workers = MAX_RECORD_LANES;
    PairBinding pair = {0};
    if (sy->has_pair && !lp_recipe_pair_bind(sy->pair_pattern, f->path, &pair)) {
        fprintf(stderr, "%s: %s does not match declared pair pattern %s\n", r->name, f->path, sy->pair_pattern);
        file_read_failed(f,"input does not match the declared pair pattern"); return;
    }
    RecordWorker *part = calloc(1, sizeof *part), *lanes = calloc(workers, sizeof *lanes);
    RecordPipeline *pipeline = calloc(1, sizeof *pipeline);
    if (!part || !lanes || !pipeline) { perror("record workers"); exit(2); }
    *part = (RecordWorker){.r=r, .s=sy, .pair=pair, .hw=hw}; record_worker_outputs(part);
    *pipeline = (RecordPipeline){.recipe=r, .file=f, .say=sy, .source=src, .length=n, .input=input,
        .result=part, .workers=lanes, .worker_count=workers, .filename=fname, .stem=fstem, .file_scope=file_scope, .names_file=names_file, .pair=pair};
    read_records(pipeline);
    record_workers_free(lanes, workers); pipeline->workers = NULL;
    if (pipeline->failed) {
        file_read_failed(f,"record processing failed");
        record_workers_free(part, 1); free(pipeline); return;
    }
    if (pipeline->deferred.first) {
        f->partial = 1; pipeline->source = NULL; pipeline->length = 0; pipeline->input = NULL;
        if (!f->emit) pending_outputs(pipeline);
        RecordPipeline *head = __atomic_load_n(&source_pending, __ATOMIC_ACQUIRE);
        do { pipeline->next = head; } while (!__atomic_compare_exchange_n(&source_pending, &head, pipeline, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
        return;
    }
    finish_laid(pipeline);
}
static int pending_file_order(const void *a, const void *b){
    const RecordPipeline *x = *(RecordPipeline *const *)a, *y = *(RecordPipeline *const *)b;
    return x->file->order < y->file->order ? -1 : x->file->order > y->file->order;
}
static int source_drain(source_file_ready_fn ready, void *context, int final){
    RecordPipeline *head = __atomic_exchange_n(&source_pending, NULL, __ATOMIC_ACQ_REL);
    size_t count = 0; for (RecordPipeline *p = head; p; p = p->next) count++;
    int force_poll = source_defer_reads_used;
    source_defer_reads_used = 0;
    uint32_t max_eval = 1;
    for (RecordPipeline *p = head; p; p = p->next) if (p->worker_count > max_eval) max_eval = p->worker_count;
    int par_files = (count >= 16 && !omp_in_parallel());
    uint32_t par_threads = par_files ? (uint32_t)omp_get_max_threads() : 1u;
    if (par_threads > (uint32_t)count) par_threads = (uint32_t)count;
    if (par_threads < 1u) par_threads = 1u;
    if (par_files && par_threads > max_eval) max_eval = par_threads;
    RecordPipeline **files = count ? malloc(count * sizeof *files) : NULL;
    RecordWorker *evaluation = count ? calloc(max_eval, sizeof *evaluation) : NULL;
    if (count && (!files || !evaluation)) { perror("source continuations"); exit(2); }
    size_t at = 0; for (RecordPipeline *p = head; p; p = p->next) { files[at++] = p; p->evaluators = evaluation; }
    if (count) lp_sort(files, count, sizeof *files, pending_file_order);
    if (force_poll && !final) {
        for (size_t i = 0; i < count; i++) {
            DeferredRecords *dr = &files[i]->deferred;
            dr->bound_revision = 0; dr->bind_backoff = 0;
            dr->evaluated_revision = 0; dr->eval_backoff = 0;
            for (DeferredJob *j = dr->first; j; j = j->next) j->tried = 0;
        }
    }
    size_t par_chunk = count >= (size_t)par_threads * 16u ? 16u : 1u;
    uint64_t before;
    do {
        before = keys_revision();
        if (par_files && par_threads > 1u) {
            #pragma omp parallel for num_threads(par_threads) schedule(dynamic, par_chunk)
            for (size_t i = 0; i < count; i++) {
                int tid = omp_get_thread_num();
                const File *prev_file = table_reading_file(files[i]->file);
                const PairBinding *prev_pair = record_selection_pair(files[i]->pair.active ? &files[i]->pair : NULL);
                uint32_t saved_wc = files[i]->worker_count;
                files[i]->evaluators = &evaluation[tid];
                files[i]->worker_count = 1u;
                deferred_bind(files[i], final);
                files[i]->worker_count = saved_wc;
                files[i]->evaluators = evaluation;
                record_selection_pair(prev_pair);
                table_reading_file(prev_file);
            }
        } else {
            for (size_t i = 0; i < count; i++) deferred_bind(files[i], final);
        }
    } while (keys_revision() != before);
    if (par_files && par_threads > 1u) {
        #pragma omp parallel for num_threads(par_threads) schedule(dynamic, par_chunk)
        for (size_t i = 0; i < count; i++) {
            int tid = omp_get_thread_num();
            const File *prev_file = table_reading_file(files[i]->file);
            const PairBinding *prev_pair = record_selection_pair(files[i]->pair.active ? &files[i]->pair : NULL);
            uint32_t saved_wc = files[i]->worker_count;
            files[i]->evaluators = &evaluation[tid];
            files[i]->worker_count = 1u;
            deferred_finish(files[i], final);
            files[i]->worker_count = saved_wc;
            files[i]->evaluators = evaluation;
            record_selection_pair(prev_pair);
            table_reading_file(prev_file);
        }
    }
    int failed = 0;
    for (size_t i = 0; i < count; i++) {
        RecordPipeline *pipeline = files[i]; File *file = pipeline->file;
        if (!(par_files && par_threads > 1u)) deferred_finish(pipeline, final);
        if (file->emit) {
            RecordWorker *result = pipeline->result;
            if (file->emit(file->emit_context, result->things.c, result->things.n,
                           result->meta.c, result->meta.n, &result->ev)) failed = 1;
            result->things.n = result->meta.n = result->ev.n = 0;
        }
        if (pipeline->deferred.first) {
            if (!file->emit) {
                pending_outputs(pipeline);
                if (!failed && ready && ready(context, file)) failed = 1;
                free(file->ev.e); file->ev = (Events){0};
            }
            pipeline->evaluators = NULL;
            RecordPipeline *pending = __atomic_load_n(&source_pending, __ATOMIC_ACQUIRE);
            do { pipeline->next = pending; } while (!__atomic_compare_exchange_n(&source_pending, &pending, pipeline, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
            continue;
        }
        if (!file->emit) file->partial = 0;
        deferred_close(&pipeline->deferred); finish_laid(pipeline);
        if (!failed && ready && ready(context, file)) failed = 1;
    }
    if (evaluation) record_workers_free(evaluation, max_eval);
    free(files); return failed;
}
int say_source_has_pending(void){ return __atomic_load_n(&source_pending, __ATOMIC_ACQUIRE) != NULL; }
int say_source_poll(source_file_ready_fn ready, void *context){ return source_drain(ready, context, 0); }
int say_source_end(source_file_ready_fn ready, void *context){
    int failed = source_drain(ready, context, 1); source_active = 0; return failed;
}
void attest_layout(const Recipe *r, File *f, const uint8_t *src, size_t n){ read_laid(r, f, src, n, NULL, NULL); }
void attest_input(const Recipe *r, File *f, const SInput *input){ read_laid(r, f, NULL, 0, NULL, input); }
void say_highway(const Recipe *r, File *f, const uint8_t *src, size_t n, Hw *hw){
    read_laid(r, f, src, n, hw, NULL);
    if (f->read_error) exit(2); /* ROM compilation has no ingest coordinator. */
}
