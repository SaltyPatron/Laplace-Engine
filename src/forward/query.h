/* Query policy and navigation. Record readers do not depend on these declarations. */
#ifndef LAPLACE_QUERY_H
#define LAPLACE_QUERY_H
#include "engine.h"
#include "laplace/envelope.h"
#include "laplace/highway.h"

/* ---- the personality firmware: a pull's decisions, read from a file, never from the records (firmware.c) */
enum { FW_HOP, FW_SEARCH, FW_TRANSLATE, FW_FOLLOWS, FW_PULL, FW_OPS };
enum { FW_FRECHET, FW_OUTLIERS, FW_DTW, FW_EDR, FW_FRECHET_SUB, FW_HAUSDORFF };
enum { FW_TAKE_FACT, FW_TAKE_SEGMENT, FW_TAKE_ATTESTATIONS, FW_TAKE_CONSTITUENTS, FW_TAKE_CHAIN };
enum { FW_TIE_FIRST, FW_TIE_DRAW, FW_TIE_ASK };
enum { FW_E_GROUNDS, FW_E_CONTINUITY, FW_E_AGREE, FW_E_COOCCUR, FW_E_WALKS, FW_E_SHAPE, FW_E_CONFIDENCE, FW_E_SHARED, FW_E_HEADS, FW_E_LEXICAL, FW_E_BINDINGS, FW_E_KEYS };
extern const char *const lp_election_key[FW_E_KEYS];
#define FW_CHAIN 8
#define FW_ALTS 4
#define FW_NAMES 128
#define FW_PROP_NAMES 256
#define FW_TAKES 16
#define FW_WEIGHS 256
enum { FB_PREDICATE, FB_LEMMA, FB_SENSE, FB_SLOT, FB_ALIAS, FB_PRON_TYPE, FB_INTERROGATIVE,
       FB_AUX, FB_PASSIVE_AUX, FB_DET, FB_VOICE, FB_PASSIVE, FB_AGENT, FB_CASE, FB_ARG_PREFIX, FB_NULL_ARGUMENT,
       FB_OCCURRENCE, FB_SURFACE, FB_COUNT };
typedef struct {
    char path[4200];
    lp_id source_signature;
    double k, lambda;                                 /* how far below its rating a standing must hold; operational hop tax */
    double domain_penalty, witness_decay, confidence_floor; /* user relevance: cross-domain sense mismatch penalty, witness-order decay, min standing confidence */
    int has_domain_penalty, has_witness_decay;
    int fan, hops;
    int emit;                                         /* how many constituents a turn may emit (the emission budget STEER is given) */
    double enough;                                    /* a turn is complete when no more than this of what its obligations owed is still owed (0: all of it answered) */
    double top_within;                                /* 0: the top every time; else how near a tie has to be */
    double fact;                                      /* the trust at which a curated member is returned as one fact; above 1: never */
    int order_witness;                                /* on an open claim, the witness's own order before the standing */
    int shape; double shape_n;
    int walks, steps, walk_fan, nearest, rounds, breadth; double restart;   /* walk_fan=0 distributes the complete batch. nearest<0 measures eligible curves directly. */
    double sure;                                      /* how many standard errors of the walks separate two counts; within them, the walks cannot tell two apart */
    double lift;                                      /* how much more often than its base rate a word must be observed beside an occurrence to ground it */
    int elect[FW_E_KEYS], nelect;                     /* the election order: the evidence keys a proposal is compared by, first to last */
    int tie, seed_session;                            /* what a real tie gets (first, draw, ask); whether the seed holds the session and turn */
    int ooda_rounds, multi_tier, combine_clauses, evidence_layers, window;
    int min_tier, max_tier;
    char verifier[64];
    char self_name[96];
    char perspective[4][96]; int nperspective;
    char require_mask_bank[FW_NAMES][32], require_mask_val[FW_NAMES][64]; int nrequire_mask;
    char forbid_mask_bank[FW_NAMES][32], forbid_mask_val[FW_NAMES][64]; int nforbid_mask;
    double salience_floor;
    int loss_exclude_refused, loss_exclude_internal, loss_claim_endpoints, loss_windows, loss_inline_windows;
    int standalone_readings;
    double novelty_anchor, novelty_floor;             /* QR residual thresholds for multi-step anti-repetition */
    double planner_w_relax, planner_w_intersect, planner_w_extend, planner_w_discriminate, planner_emit_floor; /* closed-loop deficit planner weights */
    char ask_ambiguous[192], ask_tie[192];            /* voice strings for ambiguous/tie clarification (Sequence/Firmware.md 18.13) */
    int contrast_controls, discover, discover_paths, discovery_rounds;
    char contrast_relation[96], contrast_object[96]; /* witnessed outcome to contrast */
    char declaration_relation[96]; /* identifier binding for code synthesis */
    char operation_notation[96], operation_definition[96]; /* recipe-declared notation & definition relations for APPLY */
    char refuse_predicate[FW_NAMES][96], refuse_witness[FW_NAMES][96]; int nrefuse_predicate, nrefuse_witness;
    /* Alternating subject lists and property selectors. Pairs are checked
     * together before the firmware is activated. */
    char property[FW_PROP_NAMES][96]; int nproperty;
    /* One resolved handle for every named reader predicate, grouped by
     * section key. Band ordinals occupy bits 1..31 of the SQL band mask. */
    char read_key[FW_NAMES][32], read_name[FW_NAMES][96];
    lp_id read_id[FW_NAMES];
    int nread, nbands;
    char lateral_relation[FW_NAMES][96]; int nlateral_relation;
    char specialize_relation[FW_NAMES][96]; int nspecialize_relation;
    char generalize_relation[FW_NAMES][96]; int ngeneralize_relation;
    char attribute_predicate[FW_NAMES][96]; int nattribute_predicate;
    char rivalry_prominence[FW_NAMES][96]; int nrivalry_prominence;
    char rivalry_exclusive[FW_NAMES][96]; int nrivalry_exclusive;
    char taxonomic_equiv[FW_NAMES][96]; int ntaxonomic_equiv;
    char taxonomic_isa[FW_NAMES][96]; int ntaxonomic_isa;
    char taxonomic_sub[FW_NAMES][96]; int ntaxonomic_sub;
    char negate[FW_NAMES][96], negate_relation[FW_NAMES][96], scope_stop[FW_NAMES][96]; int nnegate, nnegate_relation, nscope_stop;
    char only_predicate[FW_NAMES][96]; int nonly_predicate;
    char frame[FB_COUNT][96]; int nframe;
    char agreement[FW_NAMES][96]; int nagreement;
    lp_id agreement_ids[FW_NAMES];
    char role_frame[FW_NAMES][96]; int nrole_frame;
    lp_id role_frame_ids[FW_NAMES];
    char role_pred_class[FW_NAMES][96]; int nrole_pred_class;
    lp_id role_pred_class_ids[FW_NAMES];
    char internal_bank[FW_NAMES][96]; int ninternal_bank;
    char prevalence[96]; int prevalence_pair;      /* prevalence_pair: the count is of the pair [word, concept] itself */                              /* the relation by which a source counts a word's concepts (a tagged corpus): the prior of a fork */   /* when any is named, only strands whose relation is one of these are read: one head, or a few, alone */
    struct { int what, n; } take[FW_TAKES]; int ntake; /* a pull's steps, in order */
    char weigh_name[FW_WEIGHS][96]; double weigh[FW_WEIGHS]; int nweigh;
    char role_by[96], role_name[FW_WEIGHS][96]; double role[FW_WEIGHS]; int nrole;      /* how hard a word pulls, by what is attested of it under role_by (its part of speech) */
    char chain[FW_ALTS][FW_CHAIN][96]; int nchain[FW_ALTS], nalt;                                             /* the relations a pull follows from the word that pulls hardest, in order */
    char equivalent_keys[32];
    char lexical[4][96], gloss[2][96], equiv[FW_NAMES + 1][96], usages[2][96]; int nequiv;                                                                         /* translation: the recipe, the thing it names a lexicalization, and its parts that are the language and the concept; the recipe and the part whose relation says what is shown of a concept; the recipe and the part whose relation states how often a sense is observed (usages, pull.c) */
    char up[FW_CHAIN][96]; int nup; char language[2][96];
    char gloss_predicate[FW_CHAIN * 2][96]; int ngloss_predicate;
    char gloss_reading[FW_CHAIN * 2][96]; int ngloss_reading;
    lp_id gloss_reading_id[FW_CHAIN * 2];
    char subclass_reading[FW_CHAIN * 2][96]; int nsubclass_reading;
    lp_id subclass_reading_id[FW_CHAIN * 2];
    char subclass_link[FW_CHAIN][96]; int nsubclass_link;
    lp_id subclass_link_id[FW_CHAIN];
    char copula_arc[FW_CHAIN][96]; int ncopula_arc;
    lp_id copula_arc_id[FW_CHAIN];
    char catalog_type[FW_CHAIN][96]; int ncatalog_type;
    lp_id catalog_type_id[FW_CHAIN];
    char catalog_start[FW_CHAIN][96]; int ncatalog_start;
    lp_id catalog_start_id[FW_CHAIN];
    char observation_witness[FW_NAMES][96]; int nobservation_witness;
    lp_id observation_witness_id[FW_NAMES];
    char catalog_end[FW_CHAIN][96]; int ncatalog_end;
    lp_id catalog_end_id[FW_CHAIN];
    char translate_reading[FW_CHAIN * 2][96]; int ntranslate_reading;
    lp_id translate_reading_id[FW_CHAIN * 2];
    char provenance_reading[FW_CHAIN * 2][96]; int nprovenance_reading;
    lp_id provenance_reading_id[FW_CHAIN * 2];
    char label_reading[FW_CHAIN * 2][96]; int nlabel_reading;
    lp_id label_reading_id[FW_CHAIN * 2];
    char provenance_predicate[FW_CHAIN][96]; int nprovenance_predicate;
    char arith_sub[FW_CHAIN * 2][96]; int narith_sub;
    lp_id arith_sub_id[FW_CHAIN * 2];
    char arith_add[FW_CHAIN * 2][96]; int narith_add;
    lp_id arith_add_id[FW_CHAIN * 2];
    char arith_mul[FW_CHAIN * 2][96]; int narith_mul;
    lp_id arith_mul_id[FW_CHAIN * 2];
    char arith_currency[FW_CHAIN * 2][96]; int narith_currency;
    lp_id arith_currency_id[FW_CHAIN * 2];
    char arith_freq[FW_CHAIN][96]; int narith_freq;
    lp_id arith_freq_id[FW_CHAIN];
    char arith_hour[FW_CHAIN][96]; int narith_hour;
    lp_id arith_hour_id[FW_CHAIN];
    char arith_ratio[FW_CHAIN * 2][96]; int narith_ratio;
    lp_id arith_ratio_id[FW_CHAIN * 2];
    char transfer_acquire[FW_CHAIN * 2][96]; int ntransfer_acquire;
    lp_id transfer_acquire_id[FW_CHAIN * 2];
    char transfer_release[FW_CHAIN * 2][96]; int ntransfer_release;
    lp_id transfer_release_id[FW_CHAIN * 2];
    char chess_concepts[7][96], chess_context[FW_CHAIN][96];
    char chess_queenside[FW_CHAIN][96], chess_kingside[FW_CHAIN][96];
    int nchess_concepts, nchess_context, nchess_queenside, nchess_kingside;
    lp_id chess_concept_id[7], chess_context_id[FW_CHAIN];
    lp_id chess_queenside_id[FW_CHAIN], chess_kingside_id[FW_CHAIN];
    char polar[2][96]; int npolar;
    lp_id polar_id[2];
    char polar_evidence[4][96]; int npolar_evidence;
    lp_id comparative_feature_id, superlative_feature_id, example_relation_id;
    char polar_terminals[FW_CHAIN][96]; int npolar_terminals;
    lp_id polar_terminal_id[FW_CHAIN];
    char kinship_gender[3][96]; int nkinship_gender;
    lp_id kinship_gender_id[2];
    char genitive[3][96]; int ngenitive;
    lp_id genitive_feature_id, genitive_relation_id;
    char possessive_feature[2][32]; int npossessive_feature;
    lp_id possessive_feature_id;
    char article_feature[2][32]; int narticle_feature;
    lp_id article_feature_id;
    char abbr_feature[2][32]; int nabbr_feature;
    lp_id abbr_feature_id;
    struct {
        char concept[32];
        char word[12];
        int gender;
        int canonical;
        lp_id concept_id;
    } kinship[64];
    int nkinship;
    char activity[FW_CHAIN][96]; int nactivity;
    char sense_predicate[FW_CHAIN][96]; int nsense_predicate;
    char label_predicate[FW_CHAIN][96]; int nlabel_predicate;
    char response_predicate[FW_CHAIN][96]; int nresponse_predicate;
    struct { const lp_list *subjects, *axis; size_t position; int binary, any_subject; lp_id predicate; } slot[FW_PROP_NAMES/2];
    struct { int ready; lp_id image_id, declaration_relation; lp_mask256 require_mask_bits, forbid_mask_bits; lp_id self_entity, perspective_addressee, perspective_speaker; lp_id provenance_pred[FW_CHAIN]; lp_id activity[FW_CHAIN]; lp_id frame[FB_COUNT]; lp_id prevalence; lp_id only[FW_NAMES], refuse[FW_NAMES], refuse_witness[FW_NAMES], lateral[FW_NAMES], specialize[FW_NAMES], generalize[FW_NAMES], attribute[FW_NAMES], rivalry_prominence[FW_NAMES], rivalry_exclusive[FW_NAMES], taxonomic_equiv[FW_NAMES], taxonomic_isa[FW_NAMES], taxonomic_sub[FW_NAMES], negate[FW_NAMES], negate_relation[FW_NAMES], scope_stop[FW_NAMES], weigh[FW_WEIGHS], role_by, role[FW_WEIGHS], chain[FW_ALTS][FW_CHAIN], up[FW_CHAIN], language[2], gloss_rel[FW_CHAIN * 2], sense_rel[FW_CHAIN], label_rel[FW_CHAIN], response_rel[FW_CHAIN]; } id;
} Firmware;                                           /* id: every name above as the entity it is, computed once a pass (firmware_ids) */
/* ---- the lookups the forward pass is made of (pull.c) */
typedef struct { lp_id id; const lp_id *part; int np; lp_rating r; int64_t matches; double conf; int position; } Claim;   /* a claim is a tuple: a pair, three parts, or a longer path */
typedef struct { lp_rating r; int64_t matches; lp_id claim; } ClaimStanding;
const char *firmware_path(void);                     /* LAPLACE_FIRMWARE, or firmware/program.firmware beside the recipes */
Firmware firmware_for(const char *path, int op);
int firmware_collect_internal(const Firmware *fw, const lp_highway *hw, lp_idmap *ids);
int firmware_loss_exclusions(const Firmware *fw,lp_idmap *ids);
void firmware_standalone_predicates(const Firmware *fw,lp_idmap *middle);
int firmware_routes(const Firmware *fw, const char *path);
int firmware_load_checked(const char *path, int op, Firmware *out, char *err, size_t err_cap);
int firmware_take_count(const Firmware *fw, int what, int fallback);
const Firmware *firmware_ids(Firmware *);            /* the firmware's names as entities: computed the first time they are asked, once a pass */
int firmware_relation_id(lp_text *,const char *,const char *,lp_id *,char *,size_t);
int firmware_ids_checked(Firmware *fw, char *err, size_t err_cap);
int firmware_source_image(const Firmware *, lp_text *, lp_id *, char *, size_t);
typedef struct { lp_idmap *aliases; lp_id sense, gloss, eq[FW_NAMES]; int np, lang, concept, has_gloss, neq, has_usage; } Lexicalization;
int lexicalization_of(lp_text *, const Firmware *, Lexicalization *);
void lp_code_aliases(const Lexicalization *,lp_idmap *);
void lp_language_codes(PGconn *,const Lexicalization *,lp_idmap *,double,int *,const lp_id *,int,int);
const char *firmware_internal_bank(const Firmware *fw, const lp_highway *hw, const lp_id *id);
void firmware_say(const Firmware *, int op);
lp_ref entity_named(lp_text *, const char *text, lp_ref *parts, size_t cap, size_t *np);      /* a text's trunk, computed here */
void   show_ref(FILE *report, const char *label, const lp_ref *r);
int    middle_refused(const lp_id *part, int np);
/* Returned claims and all operands share one allocation; release with free(). */
Claim *claim_block(size_t count,size_t operands);
Claim *claims_from_holds(const Hold *,int count,double k,int *n);
Claim *claims_like(PGconn *, const lp_id *part, const int *have, int fan, double k, int *n, int *capped);
Claim *claims_like_n(PGconn *, const lp_id *part, const int *have, int np, int fan, double k, int *n, int *capped);
Claim *claims_of(PGconn *, const lp_id *e, int fan, double k, int *n, int *capped);    /* every claim that holds an entity */
typedef enum { CLAIM_ANY, CLAIM_FIRST, CLAIM_LAST } ClaimPosition;
Claim *claims_each(PGconn *, const lp_id *keys, int nk, const lp_id *rel, ClaimPosition position, int fan, double k, int *n, int **src);   /* the claims of each of a set, one set: src[i] is the place in keys of claim i */
void   positions_of(PGconn *, Claim *, int n);
/* Returns reads performed, or -1 when an unresolved position needs a second read. */
int    claim_position_reads(PGconn *, Claim *, int n, bool allow_holders);
int    claim_by_position(const void *, const void *);
int    claim_by_conf(const void *, const void *);
int    refused(PGconn *, lp_text *, const Firmware *, Claim *, int n);
void   weights_named(lp_text *, const Firmware *, lp_id *ids);                           /* the kinds a firmware weighs, as entities */
double firmware_relation_weight(const Firmware *fw, const lp_id *rel);
double firmware_claim_weight(const Firmware *fw, const lp_highway *hw, const lp_id *subj, const lp_id *rel, const lp_id *obj);
double strand_weight(const Firmware *, const lp_id *ids, const lp_id *part, int np);     /* how hard a claim of these parts is allowed to pull */
void   weighed(lp_text *, const Firmware *, Claim *, int n);
const lp_bank *lp_role_bank(const lp_highway *,const Firmware *);
int lp_mask_role(const lp_highway *,const lp_bank *,const Firmware *,lp_mask);
void   roles_of(PGconn *, Firmware *, const lp_id *seq, const uint8_t *word, const lp_mask *masks, int n, double *out, lp_id *reading, int *votes, int *seen, uint64_t *trips);   /* how hard each word pulls by what the observations of its run say it is where it stands; -1: nothing does */
void   take_top(Claim *, int n, int want, const Firmware *, unsigned *seed);              /* the top, or as near a tie as the firmware allows (seed NULL: the top) */
typedef int (*ChainFork)(void *ctx, const Claim *cl, int n);           /* at a fork of a chain: the branch to take, or -1 for the chain's own order */
int    chain_follow(PGconn *, Reader *, Firmware *, const lp_id *word, const lp_id *reading, unsigned *seed, ChainFork fork, void *fork_ctx, lp_id *answer, ClaimStanding *last, int *alt);                             /* each claim's confidence by its weight, and the set in that order */                  /* what the firmware refuses, taken out */

int lp_query_held(PGconn *leased,FILE *report,int argc,char **argv);
int lp_query_firmware(PGconn *leased,FILE *report,int argc,char **argv);
int firmware_report(FILE *,const Firmware *,int,const char *,int);
int lp_query_fills(PGconn *leased,FILE *report,int argc,char **argv);
int lp_query_status(PGconn *leased,FILE *report,int argc,char **argv);
int lp_query_joins(PGconn *leased,FILE *report,int argc,char **argv);
int lp_query_pgn(PGconn *leased,FILE *report,int argc,char **argv);
int lp_query_plan(PGconn *,FILE *,int,char **);
int lp_query_sources(PGconn *leased,FILE *report,int argc,char **argv);
int lp_query_text(PGconn *leased,FILE *report,int argc,char **argv);
int lp_query_hop(PGconn *leased,FILE *report,int argc,char **argv);
int lp_query_degrees(PGconn *leased,FILE *report,int argc,char **argv);
int lp_query_translate(PGconn *leased,FILE *report,int argc,char **argv);
int lp_query_pull(PGconn *leased,FILE *report,int argc,char **argv);
int cmd_hop(int argc, char **argv);
int cmd_translate(int argc, char **argv);
int cmd_degrees(int argc, char **argv);
int cmd_pull(int argc, char **argv);
int cmd_turn(int argc, char **argv);
lp_id *lp_parse_id_selection(const char *text, int *count);
int cmd_contrast(int argc, char **argv);
int cmd_said(int argc, char **argv);                 /* program.c: a turn said elsewhere, witnessed as laplace turn witnesses its own */
int cmd_text(int argc, char **argv);
int cmd_firmware(int argc, char **argv);
int cmd_uci(int argc, char **argv);
int cmd_deduce(int argc, char **argv);
int lp_program_deduce(PGconn *pg, const Firmware *fw_in, const char *witness_name,
                      const char *const *seeds, int nseeds,
                      int max_pivot_degree, int max_per_anchor, int limit,
                      double min_conf, int cross_only, int dry, int as_json,
                      FILE *out_stream, lp_id *trunk_out, int *emitted_out);
void   refuse_named(const Firmware *fw);                                 /* the predicates this pass's firmware refuses */

/* Structural privilege rings separating control, first-party user turns, and
 * untrusted observed data (documents, emails, tool outputs) through RESOLVE,
 * BIND, HistoryIndex, and WITNESS. */
enum {
    LP_RING_CONTROL  = 0,
    LP_RING_USER     = 1,
    LP_RING_OBSERVED = 2
};

typedef struct {
    const char *text;
    int assistant;
    uint8_t ring;       /* 0 defaults to LP_RING_USER */
    lp_id source_id;    /* optional content/witness handle (doc_id) for Ring-2 data */
    const char *label;  /* optional Ring-2 source label (e.g. "email", "document", "tool") */
} LpPriorMessage;

typedef struct LpForwardRequest {
    PGconn            *pg;
    const char        *conninfo;
    Firmware          *fw;
    const uint8_t     *prompt_text;
    size_t             prompt_len;
    const char        *user;
    const char        *session;
    const char        *responder;
    int64_t            seed_value;
    int                read_only;
    int                max_emit;
    double             temperature;
    const char *const *stop_sequences;
    int                nstop_sequences;
    const lp_id       *witness_scope;
    int                nwitness_scope;
    int                witness_scoped;
    const lp_envelope *envelope;
    const lp_id       *discourse;
    size_t             ndiscourse;
    const LpPriorMessage *prior_messages; /* borrowed, one intact message per entry */
    size_t             nprior_messages;
    struct LpHistoryIndex **history_index; /* optional immutable segment cache, owned by the ABI handle */
    FILE              *trace_out;
    FILE              *receipt_out;
    void             (*on_step)(void *ctx, int step, const char *kind, const lp_id *id, const char *text, double grounds, int continuity, double confidence);
    void              *on_step_ctx;
    const char        *code_path;
    const char        *code_text;
    size_t             code_len;
    const char        *code_lang;
    const char        *verify_cmd;
    int                ooda_rounds;
    int                write_file;
    int                in_ooda_probe;
    const lp_id       *watch_ids;
    int                nwatch;
    const lp_id       *input_ids;
    size_t             n_input_ids;
    const char        *chess_fen;
    double             min_trust;
    int                experiment_scope; /* explicit cohort, distinct from an authority ceiling */
} LpForwardRequest;

typedef struct LpForwardResult {
    lp_id            firmware_id;
    lp_id            program_id;
    lp_id            decision_id;
    lp_id            prompt_id;
    lp_id            response_id;
    lp_id            turn_id;
    int              ordinal;
    int              turns_before;
    char            *text;
    size_t           text_len;
    char             disposition[160];
    lp_id           *emitted;
    lp_id           *emitted_claims;
    lp_id           *binding_claims;
    Ids              operation_claims;
    int              n_emitted;
    lp_work_counters work;
    const char      *pg_scan_status;
    uint64_t         pg_gin_scans;
    uint64_t         pg_postings_nominated;
    uint64_t         pg_heap_visited;
    uint64_t         pg_exact_pages;
    uint64_t         pg_lossy_pages;
    double           top_salience;
    lp_id            top_salience_id;
    double           mean_confidence;
    int              ooda_verified;
    int              ooda_unverified;
    int              ooda_rounds_run;
    lp_id            culprit_id;
    double           culprit_contrast;
    char            *patched_code;
    size_t           patched_len;
    int              exit_code;
    int              ring2_tainted;
    lp_id            ring2_source_id;
    char             error[512];
} LpForwardResult;
int lp_forward_write_work(FILE *out,const LpForwardResult *res);

int lp_forward_execute(const LpForwardRequest *req, LpForwardResult *out);
void lp_forward_result_free(LpForwardResult *out);

#endif
