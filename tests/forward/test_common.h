#ifndef LAPLACE_TESTS_FORWARD_COMMON_H
#define LAPLACE_TESTS_FORWARD_COMMON_H

#include "forward/query.h"
#include "db/publication_masks.h"
#include "forward/internal_firmware.h"
#include "forward/program_evidence.h"
#include "forward/ooda.h"
#include "forward/engine_abi.h"
#include "chess/chess_rules.h"
#include "traj_field.h"
#include "math/proof_search.h"
#include "chess/chess_search.h"
#include "codecs/codecs.h"
#include "laplace_config.h"
#include "laplace/os.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef LpEngineHandle *(*FnInit)(const char *, char *, size_t);
typedef int32_t (*FnTurn)(LpEngineHandle *, const LpEngineTurnRequest *, LpEngineTurnResponse *);
typedef void (*FnTurnFree)(LpEngineTurnResponse *);
typedef int32_t (*FnChess)(LpEngineHandle *, const LpEngineChessRequest *, LpEngineChessResponse *);
typedef int32_t (*FnMold)(LpEngineHandle *, const LpEngineMoldRequest *, LpEngineMoldResponse *);
typedef void (*FnFree)(LpEngineHandle *);

typedef struct {
    void *lib;
    FnInit init;
    FnTurn turn;
    FnTurnFree turn_free;
    FnChess chess_play;
    int32_t (*chess_cap)(void);
    FnMold mold_checkpoint;
    FnFree free_fn;
} AbiVtable;

/* Shared test utilities (test_common.c) */
AbiVtable test_load_abi_dll(const char *path);
int test_abi_read(const char *library, const char *session, const char *prompt, int32_t preset,
                  const lp_id *witness, int nwitnesses, const char *history,
                  const LpEngineChatMessage *dialogue, uint32_t count);
void test_abi_authority(const AbiVtable *abi, LpEngineHandle *h);
void test_abi_dll_offline(const AbiVtable *abi);
void test_build_witness_file(File *f, const char *witness_name, const Ref (*triples)[4], const int *np, int nclaims,
                             const char (*obs_texts)[128], int nobs);
void test_cleanup_witnesses(PGconn *pg, const char *const *names, size_t nnames);
int test_resolve_exe(const char *exe, char *out, size_t cap);
int test_live_curves(const char *db, char **words);
int test_live_cancel(const char *db, char **words, int n);
int test_live_languages(const char *db, const char *word, char **langs);

/* Session, mask, spectral & property policy checks (test_session_masks.c) */
void test_history_segments(lp_text *text);
void test_session_projection(lp_text *text);
void test_publication_masks(void);
void test_occurrence_sets(void);
void test_spectral_field(Firmware *fw);
void test_property_policy(const Firmware *fw, const lp_highway *hw, lp_text *text);

/* Predicate policy suite (test_predicate_policy.c) */
void test_predicate_policy(void);

/* Offline forward, firmware, A*, attribution, chess, OODA & standardization suites (test_offline.c) */
void test_firmware_suite(void);
void test_forward_unicode_and_multiclause(void);
void test_astar_heuristic(void);
void test_witness_attribution(void);
void test_chess_search_offline(void);
void test_ooda_ast_offline(void);
void test_contrast(void);
void test_standardization_offline(void);

/* Plane 3 (4D S^3 codepoint-curve Frechet) + Plane 4 (UCD Case_Folding/NFD) form bridge */
int lp_program_codepoint_frechet_eq(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen, double *dist_out);

/* Live DB modular suites */
int test_abi_export_scope(const AbiVtable *abi);
int test_live_envelopes(const AbiVtable *abi);
int test_live_ooda(void);
int test_live_attribution(void);
int test_live_chess(void);
int test_live_regressions(const AbiVtable *abi);
int test_live_mold(const AbiVtable *abi);

#endif
