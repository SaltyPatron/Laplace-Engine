/* Single-pass grammar-bounded record streaming, context snapshots, and event scope streams. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "structure_internal.h"
#include <omp.h>
static const SContext *record_context_snapshot(SRecords *records, TSNode node);
static int records_open(SRecords *records, const Layout *layout, const uint8_t *source, size_t length, int tail, int scopes,
                        const TSRange *ranges, uint32_t range_count){
    *records = (SRecords){0};
    if (!layout->g.compiled || layout->g.unresolved || length > UINT32_MAX) return 0;
    TSParser *parser = lp_tls_parser(layout->g.grammar_id);
    if (!parser || !ts_parser_set_included_ranges(parser, ranges, range_count)) return 0;
    size_t prefix = length; TSTree *tree;
    /* Top-level AST records need the same grammar-boundary recovery as scope
     * events. Byte-halving a large declaration can repeatedly admit only its
     * tiny leading comment and reparse the remaining megabytes. */
    int framing = tail && (layout->g.scope_count || layout->g.record_children);
    for (;;) {
        ts_parser_reset(parser);
        GInput input = {.src=source, .length=(uint32_t)prefix}; input.range.end_byte = (uint32_t)prefix;
        TSInput stream = {&input, read_input, TSInputEncodingUTF8, NULL};
        tree = ts_parser_parse_with_options(parser, NULL, stream,
            (TSParseOptions){.progress_callback=framing ? NULL : reject_recovery});
        if (tree && !ts_node_has_error(ts_tree_root_node(tree))) break;
        if (framing) {
            /* A partial packaging event can end anywhere in a byte window.
             * Use recovery only to locate the leading complete grammar nodes.
             * For flat lexical scope streams (scope_count > 0), every leading
             * child before the first error/missing node is already error-free
             * and complete, so reuse the parsed tree directly up to `complete`
             * instead of reparsing the entire multi-MB window a second time. */
            uint32_t complete = 0;
            if (tree) {
                TSNode root = ts_tree_root_node(tree);
                uint32_t count = ts_node_named_child_count(root);
                for (uint32_t i = 0; i < count; i++) {
                    TSNode child = ts_node_named_child(root, i);
                    if (ts_node_has_error(child) || ts_node_is_missing(child)) break;
                    complete = ts_node_end_byte(child);
                }
                if (complete && complete < prefix && layout->g.scope_count && !scopes) {
                    prefix = complete;
                    break;
                }
                ts_tree_delete(tree);
            }
            if (!complete || complete >= prefix) return 0;
            prefix = complete; framing = 0;
            continue;
        }
        if (tree) ts_tree_delete(tree);
        if (!tail || prefix < 2) return 0;
        /* A byte window may end inside a legal quoted field. Probe a smaller
         * grammar-valid prefix, then retain its last record as lookahead. No
         * format scanner guesses where a quote, newline or record ends. */
        prefix /= 2;
    }
    /* `levels` names successive mapping members. A syntactically valid scalar,
     * list, or missing document cannot satisfy that declared input contract.
     * Inspect the compiled node disposition once at the document boundary; no
     * corpus name, JSON scanner, or runtime node-name comparison is involved. */
    if (layout->nlevels) {
        GW worker = {.l=layout, .src=source}; TSNode root = ts_tree_root_node(tree);
        const GRule *rule = rule_at(&worker, root, 0, 0);
        while (!rule && ts_node_named_child_count(root) == 1) {
            root = ts_node_named_child(root, 0); rule = rule_at(&worker, root, 0, 0);
        }
        if (!rule || rule->what != G_GROUP || rule->list) {
            fputs("named mapping levels require an object document\n", stderr);
            ts_tree_delete(tree); return 0;
        }
    }
    GInput scope_input = {.src=source, .length=(uint32_t)prefix}; scope_input.range.end_byte = (uint32_t)prefix;
    if (scopes && layout->g.scope_count && !scope_validate(layout, ts_tree_root_node(tree), &scope_input)) { ts_tree_delete(tree); return 0; }
    TSTreeCursor *cursor = lp_tls_cursor(ts_tree_root_node(tree));
    if (!cursor) { ts_tree_delete(tree); return 0; }
    records->layout = layout; records->source = source; records->length = (uint32_t)prefix;
    records->tree = tree; records->cursor = cursor;
    records->limit = (uint32_t)prefix;
    records->header_pending = (uint8_t)(layout->ntier && layout->tier[0].header);
    return 1;
}
static int records_parallel_open(SRecords *records, const Layout *layout, const uint8_t *source, size_t length, int final, uint32_t *out_prefix);
int s_records_open(SRecords *records, const Layout *layout, const uint8_t *source, size_t length){
    uint32_t prefix = 0;
    if (records_parallel_open(records, layout, source, length, 1, &prefix)) return 1;
    return records_open(records, layout, source, length, 0, 1, NULL, 0);
}
int s_records_ranges(SRecords *records, const Layout *layout, const uint8_t *source, size_t length,
                     const TSRange *ranges, uint32_t count){
    if (!count) { *records = (SRecords){.source=source,.layout=layout}; return 1; }
    if (!records_open(records, layout, source, length, 0, 0, ranges, count)) return 0;
    if (ts_node_named_child_count(ts_tree_root_node(records->tree)) != count) {
        s_records_close(records); return 0;
    }
    return 1;
}
static int record_policy(const SRecords *records, TSNode node){
    const Layout *layout = records->layout;
    if (ts_node_end_byte(node) <= records->skip_before) return 0;
    if (ts_node_start_byte(node) == ts_node_end_byte(node)) return 0;
    if (layout->ntier) {
        const STier *tier = &layout->tier[0];
        if (tier->skip > 0 && ts_node_start_point(node).row < (uint32_t)tier->skip) return 0;
        uint32_t start = ts_node_start_byte(node), length = ts_node_end_byte(node) - start;
        if (tier->commentlen && length >= (uint32_t)tier->commentlen &&
            !memcmp(records->source + start, tier->comment, (size_t)tier->commentlen)) return 0;
    }
    GInput input = {.src=records->source, .length=records->length}; input.range.end_byte = records->length;
    GW worker = {.l=layout, .src=records->source, .input=&input};
    TSNode parent = ts_node_parent(node);
    const GRule *rule = rule_at(&worker, node, ts_tree_cursor_current_field_id(records->cursor),
                               ts_node_is_null(parent) ? 0 : ts_node_symbol(parent));
    return !rule || rule->what != G_SKIP;
}
static int record_header_fields(SRecords *records, TSNode node){
    const Layout *layout = records->layout; const GMap *grammar = &layout->g;
    TSSymbol parent = ts_node_symbol(node);
    if (!grammar->column_parents || parent >= grammar->symbol_count || !grammar->column_parents[parent]) {
        fputs("header is not a column record in the compiled grammar\n", stderr); return 0;
    }
    Layout *file_layout = malloc(sizeof *file_layout);
    if (!file_layout) { perror("file column layout"); return 0; }
    *file_layout = *layout; records->header_mark = scratch_mark(); records->file_layout = file_layout;
    GColumn *columns = scratch_alloc(S_NAMES * sizeof *columns); uint32_t count = 0;
    GInput input = {.src=records->source, .length=records->length}; input.range.end_byte = records->length;
    GW worker = {.l=layout, .src=records->source, .input=&input};
    TSTreeCursor *cursor = lp_tls_cursor(node);
    if (!cursor) return 0;
    int valid = 1;
    if (ts_tree_cursor_goto_first_child(cursor)) do {
        TSNode child = ts_tree_cursor_current_node(cursor); TSSymbol symbol = ts_node_symbol(child);
        if (!ts_node_is_named(child) || symbol >= grammar->symbol_count || !grammar->column_symbols[symbol]) continue;
        if (count == S_NAMES) { fputs("header exceeds the compiled column limit\n", stderr); valid = 0; break; }
        const uint8_t *name; uint32_t length; g_text(&worker, child, grammar->padded ? 2 : 0, &name, &length);
        if (grammar->trim) { size_t n = length; name = trimmed(name, &n); length = (uint32_t)n; }
        uint8_t *owned_name = scratch_alloc(length); if (length) memcpy(owned_name, name, length); name = owned_name;
        columns[count++] = (GColumn){.name = name, .length = length, .flags = S_FIELD_ALIAS};
        if (layout->compile_name) columns[count - 1].bindings = layout->compile_name(layout->name_program, name, length, &tls_scratch);
    } while (ts_tree_cursor_goto_next_sibling(cursor));
    lp_tls_cursor_release(cursor);
    if (!valid || !count) return 0;
    file_layout->g.columns = columns; file_layout->g.column_count = count; records->layout = file_layout;
    if (!map_count_columns(&file_layout->g, 0)) return 0;
    records->header_pending = 0; records->skip_before = ts_node_end_byte(node); return 1;
}
static int record_header(SRecords *records, TSNode node){
    if (!records->header_arena) return record_header_fields(records, node);
    SayScratch previous = scratch_enter(records->header_arena);
    int valid = record_header_fields(records, node);
    scratch_leave(records->header_arena, previous); return valid;
}
static int record_matches(const SRecords *records, TSNode node){
    const GMap *grammar = &records->layout->g;
    if (!grammar->record_name_count) return 1;
    GInput input = {.src=records->source, .length=records->length}; input.range.end_byte = records->length;
    GW worker = {.l=records->layout, .src=records->source, .input=&input};
    TSNode parent = ts_node_parent(node);
    const GRule *rule = rule_at(&worker, node, ts_tree_cursor_current_field_id(records->cursor),
                               ts_node_is_null(parent) ? 0 : ts_node_symbol(parent));
    if (!rule || rule->what != G_GROUP) return 0;
    size_t mark = scratch_mark();
    const uint8_t *name = NULL; uint32_t length = 0;
    if (rule->compiled.alias_length) { name = (const uint8_t *)rule->alias; length = rule->compiled.alias_length; }
    else if (rule->kind) { name = (const uint8_t *)rule->type; length = rule->compiled.type_length; }
    else for (int i = 0; i < rule->nname; i++) {
        TSNode key;
        if (at_path(node, &rule->compiled.name[i], &key)) { g_text(&worker, key, 0, &name, &length); break; }
    }
    if (!name) { scratch_restore(mark); return 0; }
    uint64_t hash = part_hash(name, length);
    size_t bucket = (hash ^ (hash >> 32)) & 31u; int matched = 0;
    for (uint8_t i = grammar->record_name_buckets[bucket]; i; i = grammar->record_names[i - 1].next) {
        const GRecordName *record = &grammar->record_names[i - 1];
        if (record->hash == hash && record->length == length && !memcmp(record->name, name, length)) { matched = 1; break; }
    }
    scratch_restore(mark); return matched;
}
static int record_advance(SRecords *records, int descend){
    if (descend && ts_tree_cursor_goto_first_child(records->cursor)) return 1;
    do { if (ts_tree_cursor_goto_next_sibling(records->cursor)) return 1; }
    while (ts_tree_cursor_goto_parent(records->cursor));
    if (records->chunk_count && records->chunk_index + 1 < records->chunk_count) {
        records->chunk_index++;
        records->tree = records->chunks[records->chunk_index];
        ts_tree_cursor_reset(records->cursor, ts_tree_root_node(records->tree));
        return 1;
    }
    records->done = 1; return 0;
}
static int scope_record_next(SRecords *records, SRecord *record){
    if (records->done) return 0;
    int advanced = records->started ? ts_tree_cursor_goto_next_sibling(records->cursor) : ts_tree_cursor_goto_first_child(records->cursor);
    records->started = 1;
    const GMap *grammar = &records->layout->g;
    while (advanced) {
        TSNode node = ts_tree_cursor_current_node(records->cursor); uint8_t role = scope_role(grammar, node);
        if ((role && role <= 8) || (role >= 17 && role <= 24)) {
            int selected = record_matches(records, node), header = 0;
            if (!selected && grammar->has_context) {
                GInput input = {.src=records->source, .length=records->length};
                GW worker = {.l=records->layout, .src=records->source, .input=&input};
                const GRule *rule = rule_at(&worker, node, 0, ts_node_symbol(ts_node_parent(node)));
                header = rule && rule->what == G_GROUP && rule->ncontext;
            }
            if (selected || header) {
                TSRange range;
                if (!scope_extent(grammar, node, &range)) { records->failed = records->done = 1; return 0; }
                const SContext *context = grammar->has_context ? record_context_snapshot(records, node) : NULL;
                if (records->failed) return 0;
                if (selected && role <= 8) {
                    TSNode parent = ts_node_parent(node);
                    ts_tree_cursor_reset(records->cursor, parent);
                    if (ts_tree_cursor_goto_first_child_for_byte(records->cursor, range.end_byte - 1) < 0) { records->failed = records->done = 1; return 0; }
                } else if (role <= 8) scope_push(records, node, role);
                *record = (SRecord){.node=node, .range=range, .ordinal=records->ordinal++, .header=(uint8_t)header, .context=context};
                return 1;
            }
            if (role <= 8) scope_push(records, node, role);
        } else if (role >= 9 && role <= 16) {
            if (!records->scopes || !records->scopes->count) { records->failed = records->done = 1; return 0; }
            records->scopes->count--;
        }
        advanced = ts_tree_cursor_goto_next_sibling(records->cursor);
    }
    records->done = 1; return 0;
}
static int scope_stream_next(SRecords *records, SRecord *record);
int s_record_next(SRecords *records, SRecord *record){
    if (!records->cursor || records->done) return 0;
    if (records->stream) return scope_stream_next(records, record);
    if (records->layout->g.scope_count) return scope_record_next(records, record);
    if (records->started && !record_advance(records, records->descend)) return 0;
    records->started = 1;
    const GMap *grammar = &records->layout->g;
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(records->cursor); TSSymbol symbol = ts_node_symbol(node);
        if (ts_node_start_byte(node) >= records->limit) { records->done = 1; return 0; }
        int empty_surface = grammar->record_children && grammar->record_fallback.capture[0] &&
            ts_node_eq(node,ts_tree_root_node(records->tree)) && !ts_node_named_child_count(node);
        int selected = ts_node_is_named(node) && (empty_surface || !grammar->record_children || ts_node_eq(ts_node_parent(node),ts_tree_root_node(records->tree))) && (!grammar->record_symbols ||
            (symbol < grammar->symbol_count && grammar->record_symbols[symbol])) && record_matches(records, node);
        int header = 0;
        if (!selected && grammar->record_name_count && ts_node_is_named(node)) {
            GInput input = {.src=records->source, .length=records->length}; input.range.end_byte = records->length;
            GW worker = {.l=records->layout, .src=records->source, .input=&input};
            TSNode parent = ts_node_parent(node);
            const GRule *rule = rule_at(&worker, node, ts_tree_cursor_current_field_id(records->cursor), ts_node_is_null(parent) ? 0 : ts_node_symbol(parent));
            header = rule && rule->what == G_GROUP && rule->ncontext;
        }
        if (selected || header) {
            if (ts_node_end_byte(node) > records->limit || ts_node_has_error(node)) { records->done = 1; return 0; }
            if (!record_policy(records, node)) { if (!record_advance(records, 0)) return 0; continue; }
            if (records->header_pending) {
                if (!record_header(records, node)) { records->done = records->failed = 1; return 0; }
                if (!record_advance(records, 0)) return 0;
                continue;
            }
            records->descend = (uint8_t)header;
            const SContext *context = records->layout->g.has_context ? record_context_snapshot(records, node) : NULL;
            if (records->failed) return 0;
            records->last_context = context;
            TSRange range = node_range(node);
            if (grammar->record_children && grammar->record_fallback.capture[0]) {
                range.start_byte = records->surface_end; range.start_point = records->surface_point;
                TSNode next = ts_node_next_named_sibling(node);
                if (ts_node_is_null(next) || ts_node_start_byte(next) >= records->limit) {
                    for (uint32_t i = range.end_byte; i < records->limit; i++) {
                        if (records->source[i] == '\n') { range.end_point.row++; range.end_point.column=0; }
                        else range.end_point.column++;
                    }
                    range.end_byte = records->limit;
                }
                records->surface_end = range.end_byte; records->surface_point = range.end_point;
            }
            *record = (SRecord){.node=node, .range=range, .ordinal=records->ordinal++, .header=(uint8_t)header, .context=context}; return 1;
        }
        if (!record_advance(records, 1)) return 0;
    }
}
void s_records_close(SRecords *records){
    if (records->cursor) lp_tls_cursor_release(records->cursor);
    if (records->chunk_count) {
        for (uint8_t i = 0; i < records->chunk_count; i++) if (records->chunks[i]) ts_tree_delete(records->chunks[i]);
        for (uint8_t i = 0; i < records->bridge_count; i++) if (records->bridges[i]) ts_tree_delete(records->bridges[i]);
    } else if (records->tree) ts_tree_delete(records->tree);
    if (records->file_layout) {
        free(records->file_layout);
        if (records->header_arena) records->header_arena->used = records->header_mark;
        else scratch_restore(records->header_mark);
    }
    arena_release(&records->context_arena);
    *records = (SRecords){0};
}
int s_records_context_window(SRecords *records, const Layout *layout, const uint8_t *source, size_t length,
                     int final, size_t *consumed, SayScratch *headers, SContextStream *context_stream){
    *consumed = 0;
    uint32_t par_prefix = 0;
    if (records_parallel_open(records, layout, source, length, final, &par_prefix)) {
        records->header_arena = headers;
        records->context_stream = context_stream;
        *consumed = par_prefix;
        records->limit = par_prefix;
        return 1;
    }
    if (!records_open(records, layout, source, length, !final, 1, NULL, 0)) return final ? -1 : 0;
    records->header_arena = headers;
    records->context_stream = context_stream;
    TSNode root = ts_tree_root_node(records->tree);
    SRecord record; uint32_t last = 0, previous = 0;
    while (s_record_next(records, &record)) { previous = last; last = record.range.end_byte; }
    uint32_t prefix = final ? (uint32_t)length : previous;
    if (records->failed || (!prefix && length)) {
        s_records_close(records); return final ? -1 : 0;
    }
    *consumed = prefix; records->limit = prefix;
    ts_tree_cursor_reset(records->cursor, root);
    records->started = records->done = records->failed = records->descend = 0; records->ordinal = 0;
    records->surface_end = 0; records->surface_point = (TSPoint){0,0};
    records->last_context = NULL;
    return 1;
}
int s_records_window(SRecords *records, const Layout *layout, const uint8_t *source, size_t length,
                     int final, size_t *consumed, SayScratch *headers){
    return s_records_context_window(records, layout, source, length, final, consumed, headers, NULL);
}
/* Immutable lexical context, independent of the packaging AST and input byte
 * buffer. A window projects each ancestor header once; record workers replay
 * compiled fields rather than parsing the same headers for every record. */
typedef struct ContextEntry {
    const void *owner; uint32_t start; SContext value; struct ContextEntry *next;
} ContextEntry;
struct SContextStore { ContextEntry **buckets; size_t capacity, count; };
typedef struct { SContext *context; SayScratch *arena; } ContextCapture;
static int capture_context(void *sink, int event, const SField *field){
    ContextCapture *capture = sink;
    ContextEvent *entry = arena_alloc(capture->arena, sizeof *entry);
    *entry = (ContextEvent){.field=s_context_field_copy(capture->arena, field), .event=event};
    if (capture->context->last) capture->context->last->next = entry;
    else capture->context->first = entry;
    capture->context->last = entry; return S_VISIT_OK;
}
static size_t context_bucket(const void *owner, uint32_t start, size_t capacity){
    uint64_t key = (uint64_t)(uintptr_t)owner ^ ((uint64_t)start << 32 | start);
    key ^= key >> 30; key *= UINT64_C(0xbf58476d1ce4e5b9); key ^= key >> 27;
    return (size_t)key & (capacity - 1);
}
static int scope_context_header(const Layout *layout, const GRule *rule, TSNode node, const GInput *input,
    ContextCapture *capture, SField *field){
    ContextVisitor inherited = {capture_context, capture};
    ScopeOpening opening = {.visit=context_visit, .sink=&inherited, .node=node, .header_only=1};
    if (!cursor_project(layout, node, input, scope_opening_visit, &opening, NULL, 0, 0, 0) || !(opening.action & S_VISIT_OK)) return 0;
    *field = opening.field;
    for (unsigned k = 0; k < rule->ncontext; k++) {
        TSNode header;
        if (!at_path(node, &rule->compiled.context[k], &header)) continue;
        if (header.id != node.id) {
            if (!cursor_project(layout, header, input, context_visit, &inherited, NULL, 0, 0, 0)) return 0;
        } else {
            TSTreeCursor *cursor = lp_tls_cursor(node); if (!cursor) return 0;
            int valid = 1;
            if (ts_tree_cursor_goto_first_child(cursor)) do {
                if (!cursor_project(layout, ts_tree_cursor_current_node(cursor), input, context_visit, &inherited, NULL, 0, 0, 0)) { valid = 0; break; }
            } while (ts_tree_cursor_goto_next_sibling(cursor));
            lp_tls_cursor_release(cursor); if (!valid) return 0;
        }
    }
    return 1;
}
static int scope_record_context(SRecords *records, const GInput *input, ContextCapture *capture, SField **opened, uint32_t *count){
    *opened = NULL; *count = 0;
    if (!records->scopes || !records->scopes->count) return 1;
    const Layout *layout = records->layout; SScopeState *state = records->scopes;
    SField *fields = scratch_alloc((size_t)state->count * sizeof *fields);
    GW worker = {.l=layout, .src=input->src, .input=input};
    for (uint32_t i = 0; i < state->count; i++) {
        TSNode node = state->frames[i].node;
        const GRule *rule = rule_at(&worker, node, 0, ts_node_symbol(ts_node_parent(node)));
        if (!rule || rule->what != G_GROUP || !rule->ncontext) continue;
        if (!scope_context_header(layout, rule, node, input, capture, &fields[*count])) return 0;
        (*count)++;
    }
    *opened = fields; return 1;
}
static const SContext *scope_stream_context(const SScopeStream *stream);
static const SContext *record_context_snapshot(SRecords *records, TSNode node){
    if (records->stream) return scope_stream_context(records->stream);
    SayScratch *arena = &records->context_arena;
    SContextStore *store = records->contexts;
    if (!store) { store = arena_alloc(arena, sizeof *store); *store = (SContextStore){0}; records->contexts = store; }
    TSNode parent = records->layout->g.scope_count ?
        (records->scopes && records->scopes->count ? records->scopes->frames[records->scopes->count - 1].node : (TSNode){0}) : ts_node_parent(node);
    const void *owner = parent.id; uint32_t start = ts_node_is_null(parent) ? 0 : ts_node_start_byte(parent);
    if (store->capacity) {
        for (ContextEntry *entry = store->buckets[context_bucket(owner, start, store->capacity)]; entry; entry = entry->next)
            if (entry->owner == owner && entry->start == start) return &entry->value;
    }
    if (store->count >= store->capacity / 2) {
        size_t capacity = store->capacity ? store->capacity * 2 : 128;
        if (capacity > SIZE_MAX / sizeof(ContextEntry *)) { fputs("ancestor context index overflow\n", stderr); abort(); }
        ContextEntry **buckets = arena_alloc(arena, capacity * sizeof *buckets); memset(buckets, 0, capacity * sizeof *buckets);
        for (size_t i = 0; i < store->capacity; i++) for (ContextEntry *entry = store->buckets[i], *next; entry; entry = next) {
            next = entry->next; size_t bucket = context_bucket(entry->owner, entry->start, capacity);
            entry->next = buckets[bucket]; buckets[bucket] = entry;
        }
        store->buckets = buckets; store->capacity = capacity;
    }
    ContextEntry *entry = arena_alloc(arena, sizeof *entry); *entry = (ContextEntry){.owner=owner, .start=start};
    ContextCapture capture = {&entry->value, arena};
    GInput input = {.src=records->source, .length=records->length}; input.range.end_byte = records->length;
    input.source_row = records->layout->source_row;
    size_t mark = scratch_mark(); SField *opened; uint32_t count;
    int valid = records->layout->g.scope_count ? scope_record_context(records, &input, &capture, &opened, &count) :
        record_context(records->layout, node, &input, capture_context, &capture, &opened, &count);
    if (!valid) {
        scratch_restore(mark); records->failed = 1; return NULL;
    }
    if (count) {
        entry->value.opened = arena_alloc(arena, (size_t)count * sizeof(SField)); entry->value.count = count;
        for (uint32_t i = 0; i < count; i++) entry->value.opened[i] = s_context_field_copy(arena, &opened[i]);
    }
    scratch_restore(mark);
    if (!s_context_stream_inherit(records->context_stream, &entry->value)) {
        fputs("context levels must increase through ancestor groups\n", stderr); records->failed = 1; return NULL;
    }
    size_t bucket = context_bucket(owner, start, store->capacity);
    entry->next = store->buckets[bucket]; store->buckets[bucket] = entry; store->count++;
    return &entry->value;
}

typedef struct ScopeStreamFrame {
    struct ScopeStreamFrame *parent, *next, *all;
    SayScratch *arena; size_t mark; SContext header, attributes;
    SField opening; const SContext *inherited;
    const uint8_t *name; uint32_t name_length;
    uint64_t ordinal, offset; uint8_t kind, emit;
    void *continuation;
} ScopeStreamFrame;
struct SScopeStream {
    SayScratch arena, headers; ScopeStreamFrame *top, *free, *all, *retired;
    uint8_t *prefix_seen; unsigned roots;
    uint64_t ordinal, offset, first_offset; size_t consumed; uint8_t final, begun;
};
SScopeStream *s_scope_stream_open(const Layout *layout){
    if (!layout->g.compiled || layout->g.unresolved || !layout->g.scope_count) return NULL;
    SScopeStream *stream = calloc(1, sizeof *stream); if (!stream) return NULL;
    stream->prefix_seen = arena_alloc(&stream->arena, layout->g.symbol_count);
    memset(stream->prefix_seen, 0, layout->g.symbol_count); return stream;
}
void s_scope_stream_close(SScopeStream *stream){
    if (!stream) return;
    arena_release(&stream->headers); arena_release(&stream->arena); free(stream);
}
static const SContext *scope_stream_context(const SScopeStream *stream){
    return stream->top ? (stream->top->emit ? &stream->top->attributes : stream->top->inherited) : NULL;
}
static ScopeStreamFrame *scope_stream_frame(SScopeStream *stream){
    ScopeStreamFrame *frame = stream->free;
    if (frame) stream->free = frame->next;
    else {
        frame = arena_alloc(&stream->arena, sizeof *frame); *frame = (ScopeStreamFrame){.all=stream->all}; stream->all = frame;
    }
    ScopeStreamFrame *all = frame->all;
    *frame = (ScopeStreamFrame){.arena=&stream->headers, .mark=stream->headers.used, .all=all,
        .parent=stream->top, .inherited=scope_stream_context(stream)};
    return frame;
}
static void scope_stream_recycle(SScopeStream *stream, ScopeStreamFrame *frame){
    stream->headers.used = frame->mark;
    frame->next = stream->free; stream->free = frame;
}
static TSPoint advance_point(const uint8_t *src, uint32_t from, uint32_t to, TSPoint pt){
    const uint8_t *p = src + from, *end = src + to;
    while (p < end) {
        const uint8_t *nl = memchr(p, '\n', (size_t)(end - p));
        if (!nl) { pt.column += (uint32_t)(end - p); break; }
        pt.row++; pt.column = 0; p = nl + 1;
    }
    return pt;
}
static int is_ascii_alpha(uint8_t c){ return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
static int is_blank_line_end(const uint8_t *src, uint32_t cut, uint32_t limit){
    if (cut < 2 || cut > limit || src[cut - 1] != '\n') return 0;
    int blank = (src[cut - 2] == '\n') || (cut >= 3 && src[cut - 2] == '\r' && src[cut - 3] == '\n');
    if (!blank) return 0;
    return cut == limit || (src[cut] != '\n' && src[cut] != '\r');
}
static int is_unescaped_nl(const uint8_t *src, uint32_t nl_pos, uint8_t esc){
    if (!esc) return 1;
    uint32_t bs = 0;
    for (uint32_t p = nl_pos; p > 0 && src[p - 1] == esc; p--) bs++;
    return (bs & 1u) == 0;
}
static int flat_split_kind(const Layout *layout, uint8_t *out_esc){
    *out_esc = 0;
    if (!layout->g.compiled || layout->g.unresolved) return 0;
    if (layout->g.scope_count || layout->g.has_context) return 0;
    if (layout->g.retain_syntax || layout->nlevels || layout->g.record_name_count) return 0;
    if (layout->g.quoted) return 0;
    if (layout->g.record_children && layout->g.record_fallback.capture[0]) return 0;
    if (layout->ntier >= 1) {
        const STier *t0 = &layout->tier[0];
        if (t0->header || t0->continued || t0->quoted) return 0;
        if (layout->ntier > 1 && layout->tier[1].quoted) return 0;
        uint8_t esc = (uint8_t)(layout->g.escaped ? layout->g.escaped :
            (layout->ntier > 1 && layout->tier[1].escaped ? layout->tier[1].escaped : t0->escaped));
        if (t0->seplen == 1 && t0->sep[0] == '\n') { *out_esc = esc; return 1; }
        if (t0->seplen == 2 && t0->sep[0] == '\n' && t0->sep[1] == '\n' && !esc && !t0->skip) return 2;
        return 0;
    }
    if (layout->g.escaped) return 0;
    if (!strcmp(layout->g.language, "conllu") || !strcmp(layout->g.language, "lp_conllu_records") ||
        !strcmp(layout->g.language, "brown_tagged")) return 2;
    if (!strcmp(layout->g.language, "wndb") || !strcmp(layout->g.language, "unicode_breaks") ||
        !strcmp(layout->g.language, "emoji_palette") || !strcmp(layout->g.language, "lp_bidi_character")) return 1;
    return 0;
}
static uint32_t find_safe_window_end(const uint8_t *src, uint32_t length, int split_kind, uint8_t esc){
    if (split_kind == 1) {
        /* Locate end of last complete unescaped line, then step back one line for lookahead. */
        uint32_t p = length;
        while (p > 0) {
            if (src[p - 1] == '\n' && is_unescaped_nl(src, p - 1, esc)) break;
            p--;
        }
        if (p < 2) return 0;
        uint32_t q = p - 1;
        while (q > 0) {
            if (src[q - 1] == '\n' && is_unescaped_nl(src, q - 1, esc)) break;
            q--;
        }
        return q;
    }
    /* Blank-line delimited records (\n\n or \r\n\r\n): keep final complete record as lookahead. */
    uint32_t found = 0;
    for (uint32_t p = length; p >= 2; p--) {
        if (is_blank_line_end(src, p, length)) {
            if (!found) { found = p; continue; }
            return p;
        }
    }
    return 0;
}
static uint32_t find_next_cut(const uint8_t *src, uint32_t start, uint32_t win_end, uint32_t prev_cut, int split_kind, uint8_t esc){
    if (split_kind == 1) {
        uint32_t pos = start;
        while (pos < win_end) {
            const uint8_t *nl = memchr(src + pos, '\n', (size_t)(win_end - pos));
            if (!nl) return 0;
            uint32_t idx = (uint32_t)(nl - src);
            if (is_unescaped_nl(src, idx, esc)) {
                uint32_t cut = idx + 1u;
                return (cut > prev_cut && cut < win_end) ? cut : 0;
            }
            pos = idx + 1u;
        }
        return 0;
    }
    for (uint32_t p = start < 2 ? 2 : start; p < win_end; p++) {
        if (is_blank_line_end(src, p, win_end) && p > prev_cut) return p;
    }
    return 0;
}
static void parse_flat_chunk(const Layout *layout, const uint8_t *source, uint32_t win_end,
                             uint32_t start_byte, uint32_t end_byte, TSPoint start_pt, TSPoint end_pt,
                             TSTree **out_tree, int *out_ok){
    TSParser *parser = lp_tls_parser(layout->g.grammar_id);
    if (!parser) return;
    TSRange r = {.start_point=start_pt, .end_point=end_pt, .start_byte=start_byte, .end_byte=end_byte};
    if (!ts_parser_set_included_ranges(parser, &r, 1)) return;
    ts_parser_reset(parser);
    GInput input = {.src=source, .length=win_end, .range=r};
    TSInput stream = {&input, read_input, TSInputEncodingUTF8, NULL};
    TSTree *tree = ts_parser_parse_with_options(parser, NULL, stream, (TSParseOptions){.progress_callback=reject_recovery});
    ts_parser_set_included_ranges(parser, NULL, 0);
    if (!tree) return;
    if (!ts_node_has_error(ts_tree_root_node(tree))) {
        *out_tree = tree;
        *out_ok = 1;
    } else {
        ts_tree_delete(tree);
    }
}
static int records_parallel_open(SRecords *records, const Layout *layout, const uint8_t *source, size_t length, int final, uint32_t *out_prefix){
    int max_t = omp_in_parallel() ? omp_get_num_threads() : omp_get_max_threads();
    if (max_t <= 1 || length < (256u << 10) || length > UINT32_MAX) return 0;
    uint8_t esc = 0;
    int split_kind = flat_split_kind(layout, &esc);
    if (!split_kind) return 0;
    uint32_t win_end = final ? (uint32_t)length : find_safe_window_end(source, (uint32_t)length, split_kind, esc);
    if (win_end < (256u << 10)) return 0;
    uint32_t K = (uint32_t)max_t;
    if (K > S_SCOPE_CHUNKS) K = S_SCOPE_CHUNKS;
    uint32_t max_k = win_end / (128u << 10);
    if (K > max_k) K = max_k;
    if (K < 2) return 0;
    uint32_t cuts[S_SCOPE_CHUNKS + 1]; uint32_t nc = 0;
    cuts[nc++] = 0;
    for (uint32_t c = 1; c < K; c++) {
        uint32_t target = (uint32_t)((uint64_t)win_end * c / K);
        uint32_t cut = find_next_cut(source, target, win_end, cuts[nc - 1], split_kind, esc);
        if (cut && cut > cuts[nc - 1] && cut < win_end) cuts[nc++] = cut;
    }
    cuts[nc++] = win_end;
    uint32_t nchunks = nc - 1;
    if (nchunks < 2) return 0;
    TSPoint pts[S_SCOPE_CHUNKS + 1];
    pts[0] = (TSPoint){0, 0};
    for (uint32_t c = 0; c < nchunks; c++) pts[c + 1] = advance_point(source, cuts[c], cuts[c + 1], pts[c]);
    TSTree *trees[S_SCOPE_CHUNKS] = {0};
    int ok[S_SCOPE_CHUNKS] = {0};
    if (omp_in_parallel()) {
        #pragma omp taskloop grainsize(1) shared(trees, ok, cuts, pts)
        for (uint32_t c = 0; c < nchunks; c++)
            parse_flat_chunk(layout, source, win_end, cuts[c], cuts[c + 1], pts[c], pts[c + 1], &trees[c], &ok[c]);
    } else {
        #pragma omp parallel for num_threads(nchunks) schedule(static,1)
        for (uint32_t c = 0; c < nchunks; c++)
            parse_flat_chunk(layout, source, win_end, cuts[c], cuts[c + 1], pts[c], pts[c + 1], &trees[c], &ok[c]);
    }
    for (uint32_t c = 0; c < nchunks; c++) {
        if (!ok[c] || !trees[c]) {
            for (uint32_t j = 0; j < nchunks; j++) if (trees[j]) ts_tree_delete(trees[j]);
            return 0;
        }
    }
    TSTreeCursor *cursor = lp_tls_cursor(ts_tree_root_node(trees[0]));
    if (!cursor) {
        for (uint32_t c = 0; c < nchunks; c++) ts_tree_delete(trees[c]);
        return 0;
    }
    *records = (SRecords){0};
    records->layout = layout; records->source = source; records->length = win_end; records->limit = win_end;
    records->tree = trees[0]; records->cursor = cursor;
    records->chunk_count = (uint8_t)nchunks; records->chunk_index = 0;
    for (uint32_t c = 0; c < nchunks; c++) { records->chunks[c] = trees[c]; records->chunk_end[c] = cuts[c + 1]; }
    *out_prefix = win_end;
    return 1;
}
static int scope_parallel_open(SRecords *records, const Layout *layout, const uint8_t *source, size_t length, int final, uint32_t *out_prefix){
    int max_t = omp_get_max_threads();
    if (max_t <= 1 || length < (256u << 10) || length > UINT32_MAX || !layout->g.compiled || layout->g.unresolved || !layout->g.scope_count) return 0;
    uint32_t K = (uint32_t)max_t;
    if (K > S_SCOPE_CHUNKS) K = S_SCOPE_CHUNKS;
    uint32_t max_k = (uint32_t)(length / (128u << 10));
    if (K > max_k) K = max_k;
    if (K < 2) return 0;
    uint32_t cuts[S_SCOPE_CHUNKS + 1]; uint32_t nc = 0;
    cuts[nc++] = 0;
    for (uint32_t c = 1; c < K; c++) {
        uint32_t target = (uint32_t)((uint64_t)length * c / K);
        uint32_t hi = target + 65536u; if (hi > (uint32_t)length) hi = (uint32_t)length;
        uint32_t found = 0, fallback = 0;
        for (uint32_t p = target; p + 2 < hi; p++) {
            if (source[p] == '\n') {
                uint32_t q = p + 1;
                while (q + 2 < hi && (source[q] == ' ' || source[q] == '\t') && q - (p + 1) < 8) q++;
                if (q + 1 < hi && source[q] == '<' && is_ascii_alpha(source[q + 1]) && q > cuts[nc - 1]) { found = q; break; }
            } else if (!fallback && source[p] == '<' && is_ascii_alpha(source[p + 1]) && p > cuts[nc - 1]) {
                fallback = p;
            }
        }
        uint32_t cut = found ? found : fallback;
        if (cut && cut > cuts[nc - 1] && cut < (uint32_t)length) cuts[nc++] = cut;
    }
    cuts[nc++] = (uint32_t)length;
    uint32_t nchunks = nc - 1;
    if (nchunks < 2) return 0;
    TSPoint pts[S_SCOPE_CHUNKS + 1];
    pts[0] = (TSPoint){0, 0};
    for (uint32_t c = 0; c < nchunks; c++) pts[c + 1] = advance_point(source, cuts[c], cuts[c + 1], pts[c]);
    TSTree *trees[S_SCOPE_CHUNKS] = {0};
    uint32_t last_end[S_SCOPE_CHUNKS] = {0}, prev_end[S_SCOPE_CHUNKS] = {0};
    int ok[S_SCOPE_CHUNKS] = {0};
    if (omp_in_parallel()) {
        #pragma omp taskloop grainsize(1) shared(trees, ok, last_end, prev_end, cuts, pts)
        for (uint32_t c = 0; c < nchunks; c++) {
            TSParser *parser = lp_tls_parser(layout->g.grammar_id);
            if (!parser) continue;
            TSRange r = {.start_point=pts[c], .end_point=pts[c + 1], .start_byte=cuts[c], .end_byte=cuts[c + 1]};
            if (!ts_parser_set_included_ranges(parser, &r, 1)) continue;
            ts_parser_reset(parser);
            GInput input = {.src=source, .length=(uint32_t)length, .range=r};
            TSInput stream = {&input, read_input, TSInputEncodingUTF8, NULL};
            int framing = (!final && c == nchunks - 1);
            TSTree *tree = ts_parser_parse_with_options(parser, NULL, stream,
                (TSParseOptions){.progress_callback=framing ? NULL : reject_recovery});
            ts_parser_set_included_ranges(parser, NULL, 0);
            if (!tree) continue;
            TSNode root = ts_tree_root_node(tree);
            if (!ts_node_has_error(root)) {
                trees[c] = tree; ok[c] = 1; last_end[c] = cuts[c + 1];
                if (c == nchunks - 1 && !final) {
                    uint32_t n = ts_node_named_child_count(root), l = 0, p = 0;
                    for (uint32_t i = n > 2 ? n - 2 : 0; i < n; i++) {
                        p = l; l = ts_node_end_byte(ts_node_named_child(root, i));
                    }
                    last_end[c] = l; prev_end[c] = p;
                }
            } else if (framing) {
                uint32_t n = ts_node_named_child_count(root), l = 0, p = 0;
                for (uint32_t i = 0; i < n; i++) {
                    TSNode ch = ts_node_named_child(root, i);
                    if (ts_node_has_error(ch) || ts_node_is_missing(ch)) break;
                    p = l; l = ts_node_end_byte(ch);
                }
                if (l > cuts[c]) { trees[c] = tree; ok[c] = 1; last_end[c] = l; prev_end[c] = p; }
                else ts_tree_delete(tree);
            } else {
                ts_tree_delete(tree);
            }
        }
    } else {
        #pragma omp parallel for num_threads(nchunks) schedule(static,1)
        for (uint32_t c = 0; c < nchunks; c++) {
            TSParser *parser = lp_tls_parser(layout->g.grammar_id);
            if (!parser) continue;
            TSRange r = {.start_point=pts[c], .end_point=pts[c + 1], .start_byte=cuts[c], .end_byte=cuts[c + 1]};
            if (!ts_parser_set_included_ranges(parser, &r, 1)) continue;
            ts_parser_reset(parser);
            GInput input = {.src=source, .length=(uint32_t)length, .range=r};
            TSInput stream = {&input, read_input, TSInputEncodingUTF8, NULL};
            int framing = (!final && c == nchunks - 1);
            TSTree *tree = ts_parser_parse_with_options(parser, NULL, stream,
                (TSParseOptions){.progress_callback=framing ? NULL : reject_recovery});
            ts_parser_set_included_ranges(parser, NULL, 0);
            if (!tree) continue;
            TSNode root = ts_tree_root_node(tree);
            if (!ts_node_has_error(root)) {
                trees[c] = tree; ok[c] = 1; last_end[c] = cuts[c + 1];
                if (c == nchunks - 1 && !final) {
                    uint32_t n = ts_node_named_child_count(root), l = 0, p = 0;
                    for (uint32_t i = n > 2 ? n - 2 : 0; i < n; i++) {
                        p = l; l = ts_node_end_byte(ts_node_named_child(root, i));
                    }
                    last_end[c] = l; prev_end[c] = p;
                }
            } else if (framing) {
                uint32_t n = ts_node_named_child_count(root), l = 0, p = 0;
                for (uint32_t i = 0; i < n; i++) {
                    TSNode ch = ts_node_named_child(root, i);
                    if (ts_node_has_error(ch) || ts_node_is_missing(ch)) break;
                    p = l; l = ts_node_end_byte(ch);
                }
                if (l > cuts[c]) { trees[c] = tree; ok[c] = 1; last_end[c] = l; prev_end[c] = p; }
                else ts_tree_delete(tree);
            } else {
                ts_tree_delete(tree);
            }
        }
    }
    int all_ok = 1;
    for (uint32_t c = 0; c < nchunks; c++) if (!ok[c] || !trees[c]) { all_ok = 0; break; }
    uint32_t l = last_end[nchunks - 1], p = prev_end[nchunks - 1];
    uint32_t prefix = final ? (uint32_t)length : (l && l < (uint32_t)length ? l : p);
    if (!all_ok || !prefix || prefix <= cuts[nchunks - 1]) {
        for (uint32_t c = 0; c < nchunks; c++) if (trees[c]) ts_tree_delete(trees[c]);
        return 0;
    }
    TSTreeCursor *cursor = lp_tls_cursor(ts_tree_root_node(trees[0]));
    if (!cursor) {
        for (uint32_t c = 0; c < nchunks; c++) ts_tree_delete(trees[c]);
        return 0;
    }
    *records = (SRecords){0};
    records->layout = layout; records->source = source; records->length = prefix; records->limit = prefix;
    records->tree = trees[0]; records->cursor = cursor;
    records->chunk_count = (uint8_t)nchunks; records->chunk_index = 0;
    for (uint32_t c = 0; c < nchunks; c++) { records->chunks[c] = trees[c]; records->chunk_end[c] = cuts[c + 1]; }
    records->chunk_end[nchunks - 1] = prefix;
    *out_prefix = prefix;
    return 1;
}
int s_scope_stream_window(SRecords *records, SScopeStream *stream, const Layout *layout,
    const uint8_t *source, size_t length, uint64_t offset, int final){
    uint32_t prefix = 0;
    if (scope_parallel_open(records, layout, source, length, final, &prefix)) {
        records->limit = prefix; records->stream = stream; records->ordinal = stream->ordinal;
        if (!stream->begun) { stream->first_offset = offset; stream->begun = 1; }
        stream->offset = offset; stream->final = (uint8_t)final; stream->consumed = 0;
        return 1;
    }
    if (!records_open(records, layout, source, length, !final, 0, NULL, 0)) return final ? -1 : 0;
    TSNode root = ts_tree_root_node(records->tree);
    uint32_t last = 0, previous = 0;
    if (ts_tree_cursor_goto_first_child(records->cursor)) do {
        TSNode node = ts_tree_cursor_current_node(records->cursor);
        if (ts_node_start_byte(node) >= records->limit) break;
        if (ts_node_is_named(node)) { previous = last; last = ts_node_end_byte(node); }
    } while (ts_tree_cursor_goto_next_sibling(records->cursor));
    prefix = final ? (uint32_t)length : (last && last <= records->limit && last < (uint32_t)length ? last : previous);
    if (!prefix && length) { s_records_close(records); return final ? -1 : 0; }
    records->limit = prefix; records->stream = stream; records->ordinal = stream->ordinal;
    if (!stream->begun) { stream->first_offset = offset; stream->begun = 1; }
    stream->offset = offset; stream->final = (uint8_t)final; stream->consumed = 0;
    ts_tree_cursor_reset(records->cursor, root); return 1;
}
size_t s_scope_stream_consumed(const SRecords *records){ return records->stream ? records->stream->consumed : 0; }
static int scope_stream_error(SRecords *records, TSNode node){
    fprintf(stderr, "invalid packaging scope at source byte %llu\n", (unsigned long long)(records->stream->offset + ts_node_start_byte(node)));
    records->failed = records->done = 1; return 0;
}
static int scope_stream_step(SRecords *records){
    int advanced = records->started ? ts_tree_cursor_goto_next_sibling(records->cursor) : ts_tree_cursor_goto_first_child(records->cursor);
    records->started = 1;
    while (!advanced && records->chunk_count && records->chunk_index + 1 < records->chunk_count) {
        records->chunk_index++;
        records->tree = records->chunks[records->chunk_index];
        ts_tree_cursor_reset(records->cursor, ts_tree_root_node(records->tree));
        advanced = ts_tree_cursor_goto_first_child(records->cursor);
    }
    return advanced;
}
static int scope_stream_bridge(SRecords *records, TSNode start_node, TSNode *out_node, TSRange *out_range){
    const Layout *layout = records->layout; const GMap *grammar = &layout->g;
    if (records->bridge_count >= S_SCOPE_CHUNKS) return 0;
    TSParser *parser = lp_tls_parser(layout->g.grammar_id);
    if (!parser) return 0;
    uint32_t start_byte = ts_node_start_byte(start_node);
    TSPoint start_pt = ts_node_start_point(start_node);
    uint32_t span = 65536u;
    for (;;) {
        uint32_t end_byte = (records->limit - start_byte > span) ? start_byte + span : records->limit;
        TSPoint end_pt = advance_point(records->source, start_byte, end_byte, start_pt);
        TSRange r = {.start_point=start_pt, .end_point=end_pt, .start_byte=start_byte, .end_byte=end_byte};
        if (!ts_parser_set_included_ranges(parser, &r, 1)) return 0;
        ts_parser_reset(parser);
        GInput input = {.src=records->source, .length=records->limit, .range=r};
        TSInput stream_in = {&input, read_input, TSInputEncodingUTF8, NULL};
        int allow_partial = (end_byte < records->limit);
        TSTree *bridge = ts_parser_parse_with_options(parser, NULL, stream_in,
            (TSParseOptions){.progress_callback=allow_partial ? NULL : reject_recovery});
        ts_parser_set_included_ranges(parser, NULL, 0);
        if (bridge) {
            TSNode broot = ts_tree_root_node(bridge);
            if (ts_node_named_child_count(broot) > 0) {
                TSNode first = ts_node_named_child(broot, 0);
                TSRange found;
                if (!ts_node_has_error(first) && ts_node_start_byte(first) == start_byte &&
                    scope_extent(grammar, first, &found) && found.end_byte <= records->limit &&
                    (!allow_partial || found.end_byte < end_byte)) {
                    records->bridges[records->bridge_count++] = bridge;
                    *out_node = first; *out_range = found;
                    return 1;
                }
            }
            ts_tree_delete(bridge);
        }
        if (end_byte >= records->limit) return 0;
        if (span > (UINT32_MAX / 2)) span = records->limit - start_byte; else span *= 2;
    }
}
static int scope_stream_seek_after(SRecords *records, uint32_t end_byte){
    while (records->chunk_index + 1 < records->chunk_count && end_byte >= records->chunk_end[records->chunk_index])
        records->chunk_index++;
    records->tree = records->chunks[records->chunk_index];
    TSNode root = ts_tree_root_node(records->tree);
    ts_tree_cursor_reset(records->cursor, root);
    uint32_t chunk_start = records->chunk_index ? records->chunk_end[records->chunk_index - 1] : 0;
    if (end_byte <= chunk_start) { records->started = 0; return 1; }
    if (ts_tree_cursor_goto_first_child_for_byte(records->cursor, end_byte - 1) < 0) return 0;
    records->started = 1;
    return 1;
}
static int scope_stream_next(SRecords *records, SRecord *record){
    SScopeStream *stream = records->stream; const Layout *layout = records->layout; const GMap *grammar = &layout->g;
    if (records->done) return 0;
    /* A completion is a batch boundary: its readers finish before this frame
     * returns to the active-depth pool. No per-record allocation is needed. */
    if (stream->retired) { scope_stream_recycle(stream, stream->retired); stream->retired = NULL; }
    int advanced = scope_stream_step(records);
    GInput input = {.src=records->source, .length=records->length}; input.range.end_byte = records->length; input.source_row = layout->source_row;
    GW worker = {.l=layout, .src=input.src, .input=&input};
    while (advanced) {
        TSNode node = ts_tree_cursor_current_node(records->cursor); uint8_t role = scope_role(grammar, node);
        if (ts_node_start_byte(node) >= records->limit) break;
        if (role == 252 || role == 253) {
            TSSymbol symbol = ts_node_symbol(node);
            if (stream->top || stream->roots || stream->prefix_seen[symbol] ||
                (role == 252 && stream->offset + ts_node_start_byte(node) != stream->first_offset)) return scope_stream_error(records, node);
            stream->prefix_seen[symbol] = 1;
        } else if ((role && role <= 8) || (role >= 17 && role <= 24)) {
            if (!stream->top && stream->roots && !grammar->scope_multiroot) return scope_stream_error(records, node);
            int selected = record_matches(records, node);
            const GRule *rule = rule_at(&worker, node, 0, ts_node_symbol(ts_node_parent(node)));
            int header = !selected && rule && rule->what == G_GROUP && rule->ncontext;
            if (selected || role >= 17) {
                TSRange range; int bridged = 0;
                if (!scope_extent(grammar, node, &range) || range.end_byte > records->limit) {
                    if (role <= 8 && records->chunk_count && records->chunk_index + 1 < records->chunk_count &&
                        scope_stream_bridge(records, node, &node, &range)) {
                        bridged = 1;
                    } else {
                        if (stream->final) return scope_stream_error(records, node);
                        stream->consumed = ts_node_start_byte(node); records->done = 1; return 0;
                    }
                }
                if (!stream->top) stream->roots++;
                const SContext *context = scope_stream_context(stream);
                if (bridged) {
                    if (!scope_stream_seek_after(records, range.end_byte)) return scope_stream_error(records, node);
                } else if (role <= 8) {
                    TSNode parent = ts_node_parent(node); ts_tree_cursor_reset(records->cursor, parent);
                    if (ts_tree_cursor_goto_first_child_for_byte(records->cursor, range.end_byte - 1) < 0) return scope_stream_error(records, node);
                }
                stream->consumed = range.end_byte;
                if (selected || header) {
                    *record = (SRecord){.node=node, .range=range, .ordinal=stream->ordinal++,
                        .source_offset=stream->offset + range.start_byte, .header=(uint8_t)header, .context=context};
                    records->ordinal = stream->ordinal; return 1;
                }
            } else {
                ScopeStreamFrame *frame = scope_stream_frame(stream); frame->kind = role; frame->emit = (uint8_t)header;
                frame->offset = stream->offset + ts_node_start_byte(node);
                TSNode identity;
                if (!at_path(node, &grammar->scopes[role - 1].identity, &identity)) return scope_stream_error(records, node);
                size_t mark = scratch_mark(); const uint8_t *name; uint32_t length;
                g_text(&worker, identity, 0, &name, &length);
                uint8_t *owned = arena_alloc(frame->arena, length); memcpy(owned, name, length); frame->name = owned; frame->name_length = length;
                scratch_restore(mark);
                if (!stream->top) stream->roots++;
                if (header) {
                    ContextCapture capture = {&frame->header, frame->arena};
                    ScopeOpening opening = {.visit=capture_context, .sink=&capture, .node=node};
                    mark = scratch_mark();
                    if (!cursor_project(layout, node, &input, scope_opening_visit, &opening, NULL, 0, 0, 0) || !(opening.action & S_VISIT_OK)) {
                        scratch_restore(mark); return scope_stream_error(records, node);
                    }
                    frame->opening = s_context_field_copy(frame->arena, &opening.field); scratch_restore(mark);
                    ContextCapture attributes = {&frame->attributes, frame->arena}; SField inherited;
                    mark = scratch_mark();
                    if (!scope_context_header(layout, rule, node, &input, &attributes, &inherited)) {
                        scratch_restore(mark); return scope_stream_error(records, node);
                    }
                    scratch_restore(mark); frame->attributes.parent = frame->inherited;
                    frame->attributes.opened = &frame->opening; frame->attributes.count = 1;
                    frame->ordinal = stream->ordinal++;
                }
                stream->top = frame; stream->consumed = ts_node_end_byte(node);
                if (header) {
                    *record = (SRecord){.node=node, .range=node_range(node), .ordinal=frame->ordinal, .source_offset=frame->offset,
                        .state=S_RECORD_RESERVE, .continuation=&frame->continuation, .context=frame->inherited, .projection=&frame->header};
                    records->ordinal = stream->ordinal; return 1;
                }
            }
        } else if (role >= 9 && role <= 16) {
            ScopeStreamFrame *frame = stream->top; TSNode identity;
            if (!frame || frame->kind != role - 8 || !at_path(node, &grammar->scopes[role - 9].identity, &identity)) return scope_stream_error(records, node);
            size_t mark = scratch_mark(); const uint8_t *name; uint32_t length;
            g_text(&worker, identity, 0, &name, &length);
            int matched = length == frame->name_length && !memcmp(name, frame->name, length); scratch_restore(mark);
            if (!matched) return scope_stream_error(records, node);
            stream->top = frame->parent; stream->consumed = ts_node_end_byte(node);
            if (frame->emit) {
                SField close = frame->opening; close.range.end_byte = ts_node_end_byte(node); close.range.end_point = ts_node_end_point(node);
                ContextCapture capture = {&frame->header, frame->arena}; capture_context(&capture, S_CLOSE, &close);
                stream->retired = frame;
                *record = (SRecord){.range=close.range, .ordinal=frame->ordinal, .source_offset=frame->offset,
                    .state=S_RECORD_COMPLETE, .header=1, .context=frame->inherited, .projection=&frame->header, .continuation=&frame->continuation};
                return 1;
            }
            scope_stream_recycle(stream, frame);
        } else if (!stream->top && role != 255) {
            if (role != 254) return scope_stream_error(records, node);
            size_t mark = scratch_mark(); const uint8_t *text; uint32_t length; g_text(&worker, node, 0, &text, &length);
            int valid = 1;
            for (uint32_t i = 0; i < length; i++) if (text[i] != ' ' && text[i] != '\t' && text[i] != '\n' && text[i] != '\r') { valid = 0; break; }
            scratch_restore(mark); if (!valid) return scope_stream_error(records, node);
        } else if (stream->top && stream->top->emit) {
            if (role == 254) {
                size_t mark = scratch_mark(); const uint8_t *text; uint32_t length; g_text(&worker, node, 0, &text, &length);
                int space = 1;
                for (uint32_t i = 0; i < length; i++) if (text[i] != ' ' && text[i] != '\t' && text[i] != '\n' && text[i] != '\r') { space = 0; break; }
                scratch_restore(mark);
                if (space) { advanced = scope_stream_step(records); continue; }
            }
            ScopeStreamFrame *frame = stream->top; ContextCapture capture = {&frame->header, frame->arena};
            size_t mark = scratch_mark();
            if (!cursor_project(layout, node, &input, capture_context, &capture, frame->opening.name, frame->opening.name_length, 0, 0)) {
                scratch_restore(mark); return scope_stream_error(records, node);
            }
            scratch_restore(mark);
        }
        advanced = scope_stream_step(records);
    }
    stream->consumed = records->limit; records->done = 1;
    if (stream->final && (stream->top || (grammar->scope_multiroot ? stream->roots < 1 : stream->roots != 1))) return scope_stream_error(records, ts_tree_root_node(records->tree));
    return 0;
}
