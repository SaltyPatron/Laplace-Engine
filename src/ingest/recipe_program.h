#ifndef LAPLACE_RECIPE_PROGRAM_H
#define LAPLACE_RECIPE_PROGRAM_H

/* Immutable semantic bytecode shared by the recipe compiler and record VM.
 * Construction belongs to recipe_compile.c; workers borrow this program and
 * keep all record-specific state outside it. */
#include "engine.h"
#include "structure.h"
#include "recipe_pair.h"
#include <regex.h>
#include <stdint.h>
#include <string.h>

enum { D_CONTENT = 1, D_KEY, D_REFER, D_TYPE, D_METADATA, D_OMIT, D_CODEPOINTS, D_RANGE, D_INDEX, D_PLAIN, D_PREFIX };
enum { DEFAULT_LITERAL = 1, DEFAULT_FIELD };
/* A key as a resource writes it, matched by a pattern and written as a template (\1: the pattern's first part) where it
 * writes it otherwise than those it points at write it (vn:51.2 for 51.2): the highway's lines, and a type's key. */
typedef struct KeyProgram KeyProgram;
typedef struct DiagnosticLabel DiagnosticLabel;
typedef struct { char canonical[64]; uint16_t length; } VocabularyValue;
typedef struct { char list[32], path[160], as[4][64]; int nas; regex_t re; int has_re, node, optional; KeyProgram *program;
                 lp_strmap *vocabulary; char vocabulary_name[64];
                 char crosswalk[32]; } KSpec; /* immutable, field-scoped vocabulary; or the highway tagset whose edges reach the type */
typedef struct Dis Dis;
enum { RECIPE_ARGUMENT_BYTES = 256 };
typedef struct { char name[64]; uint16_t length, tier_id, scope_key; uint8_t within, local, constructor, pair_scoped; lp_id domain; const Dis *constructor_value; } TargetCode;
struct Dis { char name[64]; int what; char arg[RECIPE_ARGUMENT_BYTES], under[64]; uint8_t key_radix, index_base, pair_scoped; KSpec k; uint64_t when;
                 struct { uint8_t off, len, wild, note; } whole, part; uint8_t el_l; const char *text;
                 TargetCode *targets; uint8_t ntargets; uint16_t name_length, arg_length, text_length;
                 DiagnosticLabel *road_label, *statement_label; uint32_t name_slot, part_slot, parent_slot; };   /* k: of a type, how its key is written; whole, part, el_l: its name as matched, split once (dis_parse); text: what a relation line words it as */
enum { KEY_PARENT = 1, KEY_CONTENT_SCOPE = 2, KEY_NUMERIC = 4 }; /* transient binding namespaces */
typedef struct { char tier[32], name[64], scope[32], under[64]; uint8_t key_radix, pair_scoped; uint64_t when; uint16_t tier_length, tier_id; lp_id source_domain, domain, parent_domain; } Pair;
typedef char AttName[RECIPE_ARGUMENT_BYTES];
typedef struct { char tier[32]; AttName *name; size_t first; int n; uint64_t when; AttName with, of; int file, nvia; } Att; /* with: content qualifying a judgment; file: a field identifier is local to its source file */
typedef struct { char tier[32], rel[64], to[64]; uint64_t when; char with[64], of[64]; int alone, whole; } Rel;     /* alone: where what it is to names nothing, the relation alone */
typedef struct { char tier[32], bank[32], slot[64]; uint64_t when; } Mark;
/* of: constituent things in source order; resolved: selectors in recipe order.
 * required rejects an unresolved operand; preserve retains nested tuple roles. */
typedef struct {
    char source[160], surface[160], first[160], last[160], separator[16];
    uint8_t length;
} FieldAlignment;
typedef struct { char tier[32], name[8][160]; int n, within, infile, span, inclusive, of, resolved, preserve;
                 uint64_t when;
                 FieldAlignment alignment;
                 char lit[8], space[8], required[8]; KSpec form[8];
                 char product[8][32]; uint8_t product_id[8]; } Thing;     /* product: NAME read by its part's native grammar as that product of it (NativeGrammar.field), resolved to product_id when the recipe compiles */
typedef struct { char tier[32], name[64]; double from, to; int mapped; } Score;
typedef struct { char name[64]; int op; char val[128]; regex_t re; } Where;
typedef struct {
    char tier[32], row[32], key[64], form[64], separator[16], adjoining[64], adjoining_value[64], verify[64];
    char tag[64], tag_bank[64], head[64], relation[64], relation_bank[64];
    char edges[64], edge[64], edge_head[64], edge_relation[64], edge_axis[64], empty_axis[64];
    uint16_t separator_length, adjoining_length;
    uint8_t thing, linear, preserve_spacing;
    const lp_layout *flags; const lp_field *white_space;
} SurfaceProgram;
typedef struct { char tier[32]; uint64_t when; const lp_trust_class *class; uint16_t length; } Dependence;
typedef struct { int what; char tier[32], say[64]; KSpec a, b; uint64_t when; } HwLine;       /* what: 1 types, 2 keyed, 3 alias, 4 maps */
typedef struct PathProgram PathProgram;
typedef struct DisProgram DisProgram;
typedef struct KeyProjection KeyProjection;
typedef struct { Layout lay; Dis dis[256]; int ndis; HwLine hw[32]; int nhw;
                 /* Built before path binding. Only the immutable arrays are shared with workers. */
                 Thing *thing; size_t thing_capacity; int nthing, has_field_axes;
                 Pair key[32]; int nkey;
                 Att *att; size_t att_capacity; int natt;
                 AttName *att_names; size_t att_names_capacity, natt_names;
                 Att pair[8]; int npair; Att hold[16]; int nhold; Rel rel[16]; int nrel;
                 Mark mark[64]; int nmark;
                 Att itself[8]; int nitself;                                 /* a TIER's thing is itself what is attested: a tuple is the claim it is */
                 Dependence dependence[8]; int ndependence;
                 Att together[8]; int ntogether;                             /* a TIER whose claims are said together: one record, witnessed once, its claims within it */
                 char stem, stemfrom; uint8_t file_qualifiers;                /* file-qualified column identifiers are resolved once per file */
                 char split[16][64]; int nsplit;                             /* a long file a grammar reads is parted before each line that begins one of these elements */
                 lp_strmap *perf;                                           /* immutable folded property-name index (UAX44-LM3) */
                 char selfmark;                                              /* what the source writes, in a value, for the code point the part is (UCD: #) */
                 regex_t about_re; int has_about, about_file;                /* an explicit filename fallback for headerless source pages */
                 struct { regex_t re; int mode; char pred[64]; uint16_t pred_length; } line[8]; int nline;    /* 0 unresolved page field; 1 claim; 2 pair; 3 unresolved heading; 4 relation; 5 relation within the page's subject */
                 char *said; size_t nsaid; int laid_line;                                  /* every word the recipe's lines write, each between spaces: a part named nowhere in them is left open (unmentioned); laid_line: the line just said lays the file out, which names its parts and reads none */
                 Dis val[256]; int nval;                                     /* value LIST NAME...: what a part means in a claim; arg: its road class's list, "" for none the highway holds */
                 Dis defaults[256]; int ndefaults;                           /* indexed field defaults; literals or compiled sibling selectors */
                 Score score[4]; int nscore; Score games[4]; int ngames; char strict[4][32]; int nstrict;   /* strict TIER: a TIER read must attest, its score a number on its scale */
                  Where where[64]; int nwhere; uint64_t whole, now;   /* whole: outermost conditions; now: conditions on the current declaration */
                 struct { char field[64]; const Dis *reference; uint64_t when; } admission[8]; int nadmission; /* closed exported domains, checked before any product/key is published */
                 /* a record's layers down its rows and its tree by head, where the recipe gives them (layers, tree): parts of the
                  * record's path beside the claims it says (record_of) */
                 struct { char tier[32], row[32], field[16][64]; int count; } layers[8]; int nlayers;
                 char tree_tier[32], tree_row[32], tree_head[64], tree_rel[64];
                 SurfaceProgram surface;
                 char pair_pattern[128]; uint8_t has_pair;
                 PathProgram *paths; DisProgram *dis_program, *value_program, *default_program; uint16_t tree_key_index; lp_id key_domain; KeyProjection *projections; } Say;

typedef struct { uint64_t key; uint16_t next, rule; uint8_t qualified; } DisEntry;
struct DisProgram { uint16_t *buckets; DisEntry *entries; size_t capacity, count; uint64_t wildcard_lengths; };
#define NAME_HASH_START UINT64_C(14695981039346656037)
#define NAME_HASH_PRIME UINT64_C(1099511628211)

struct DiagnosticLabel { const char *text; uint16_t length; uint64_t hash; };

typedef struct { const char *bytes; uint32_t length, slot; uint8_t wildcard, note; } NameCode;
enum { PATH_CHILD = 1, PATH_PARENT, PATH_ANCESTOR, PATH_SELF, PATH_POSITION };
typedef struct PathStep PathStep;
struct PathStep {
    NameCode name;
    PathStep *next, *alternative, *filter;
    const char *filter_value;
    uint32_t filter_length, position;
    uint8_t operation;
};
enum { SELECT_FIELD, SELECT_SELF, SELECT_FILE, SELECT_ELEMENTS, SELECT_UNNAMED, SELECT_LABEL,
       SELECT_SURFACE_FIRST, SELECT_SURFACE_LAST };
struct KeyProjection { const PathStep *field; lp_id domain; uint16_t tier; KeyProjection *next, *all_next; };
typedef struct { const PathStep *reference; KeyProjection *targets; } ReferenceProjection;
typedef struct { NameCode whole; PathStep *first; uint16_t source_length; uint8_t special; ReferenceProjection *projection; } PathCode;
typedef struct { uint32_t offset; PathCode *code; } PathEntry;
typedef struct { NameCode name; uint64_t hash; uint32_t next; } NamePattern;
typedef struct { const uint8_t *bytes; uint64_t hash; uint8_t length; } Mention;
struct PathProgram {
    PathEntry *entries; size_t capacity, count;
    NamePattern *names; uint32_t *name_buckets; size_t name_count, name_capacity, name_bucket_count;
    uint64_t wildcard_lengths[3]; uint32_t max_name_length; uint8_t has_positions;
    Mention *mentions; size_t mention_capacity, mention_count;
};

enum { KEY_LITERAL = 1, KEY_CAPTURE, KEY_FIELD };
typedef struct { NameCode text; uint8_t operation, capture; } KeyInstruction;
typedef struct { KeyInstruction *instructions; uint16_t count; } KeyTemplate;
struct KeyProgram { KeyTemplate forms[4]; };

static inline uint64_t selector_hash(const uint8_t *bytes, size_t length){
    uint64_t hash = NAME_HASH_START;
    for (size_t i = 0; i < length; i++) hash = (hash ^ bytes[i]) * NAME_HASH_PRIME;
    return hash;
}

static inline uint64_t disposition_key(uint64_t name, uint64_t parent, unsigned note, unsigned wildcard, unsigned qualified){
    uint64_t key = name;
    if (qualified) key ^= (parent << 1 | parent >> 63) ^ UINT64_C(0x6eed0e9da4d94a4f);
    if (note) key ^= UINT64_C(0x9e3779b97f4a7c15);
    if (wildcard) key ^= UINT64_C(0x94d049bb133111eb);
    return key;
}

int recipe_program_mentions(const PathProgram *, const uint8_t *, uint32_t);
int recipe_property_cached(const Say *, const char *, size_t);
const PathCode *recipe_program_path(const Say *, const char *);

#endif
