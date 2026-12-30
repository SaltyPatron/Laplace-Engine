#include "test_common.h"

_Static_assert(sizeof(LpEngineSubject)==104 && offsetof(LpEngineSubject,subject)==0 &&
    offsetof(LpEngineSubject,claim)==16 && offsetof(LpEngineSubject,relation)==32 &&
    offsetof(LpEngineSubject,object)==48 && offsetof(LpEngineSubject,confidence)==64 &&
    offsetof(LpEngineSubject,matches)==72 && offsetof(LpEngineSubject,text)==80 &&
    offsetof(LpEngineSubject,length)==88 && offsetof(LpEngineSubject,tier)==96,
    "Keep the public subject result layout aligned with Laplace.Core");

static const char *env_or(const char *name, const char *dflt){
    const char *v = getenv(name);
    return v && *v ? v : dflt;
}
const char *laplace_recipes(void){ return env_or("LAPLACE_RECIPES", LAPLACE_RECIPES_DEFAULT); }
const char *laplace_grammars(void){ return env_or("LAPLACE_GRAMMARS", LAPLACE_GRAMMARS_DEFAULT); }
const char *laplace_ucd(void){ return env_or("LAPLACE_UCD", LAPLACE_UCD_DEFAULT); }


AbiVtable test_load_abi_dll(const char *path){
    AbiVtable v = { 0 };
    v.lib = os_dl_open(path);
    assert(v.lib != NULL);
    v.init = (FnInit)os_dl_sym(v.lib, "lp_engine_init");
    v.turn = (FnTurn)os_dl_sym(v.lib, "lp_engine_turn");
    v.turn_free = (FnTurnFree)os_dl_sym(v.lib, "lp_engine_turn_response_free");
    v.chess_cap = (int32_t (*)(void))os_dl_sym(v.lib, "lp_engine_chess_trajectory_cap");
    v.chess_play = (FnChess)os_dl_sym(v.lib, "lp_engine_chess_play");
    v.mold_checkpoint = (FnMold)os_dl_sym(v.lib, "lp_engine_mold_checkpoint");
    v.free_fn = (FnFree)os_dl_sym(v.lib, "lp_engine_free");
    assert(v.init && v.turn && v.turn_free && v.chess_play && v.mold_checkpoint && v.free_fn);
    return v;
}

/* Read-only comparison against a selected installed or candidate DLL.
 * Never pass a database credential in argv or return private text. */
int test_abi_read(const char *library, const char *session, const char *prompt, int32_t preset,
                    const lp_id *witness, int nwitnesses, const char *history,
                    const LpEngineChatMessage *dialogue, uint32_t count){
    LpEngineAuthorityScope scope = { .witnesses=witness, .nwitnesses=nwitnesses, .scoped=1,
        .capabilities=LP_CAP_READ, .disposition=LP_DISPOSE_ALLOW };
    AbiVtable abi = test_load_abi_dll(library);
    const char *conn = getenv("LAPLACE_CONNINFO");
    if (!conn || !*conn) return 2;
    char err[512] = "", hex[33];
    LpEngineHandle *h = abi.init(conn, err, sizeof err);
    if (!h) { fputs("Failed to open the selected Engine database\n", stderr); return 1; }
    lp_envelope env = lp_envelope_preset(preset);
    LpEngineTurnRequest req = { .user="transfer-check", .session=session, .prompt=prompt, .authority=witness ? &scope : NULL,
        .firmware_path=firmware_path(), .read_only=1, .seed=1, .temperature=-1, .envelope=&env };
    LpEngineChatMessage messages[] = {
        { .role="user", .content=history }, { .role="user", .content=prompt }
    };
    if (dialogue) {
        req.messages = dialogue;
        req.nmessages = count;
    } else if (history) {
        req.messages = messages;
        req.nmessages = 2;
        if (preset!=LP_ENVELOPE_UNLIMITED) req.envelope = NULL;
    }
    LpEngineTurnResponse out = {0};
    int rc = 0;
    for (int i = 0; i < (witness && !dialogue ? 2 : 1); i++) {
        if (i) { abi.turn_free(&out); memset(&out, 0, sizeof out); }
        rc = abi.turn(h, &req, &out);
        if (rc) { fprintf(stderr,"ABI failed: %s\n",out.error); break; }
        if (witness && !i) fprintf(stderr, "first scoped call wall_us=%llu truncated=%u\n",
            (unsigned long long)out.work.wall_us, (unsigned)out.work.truncated);
    }
    if (witness) fprintf(stderr, "scoped rc=%d wall_us=%llu disposition=%s\n", rc,
                         (unsigned long long)out.work.wall_us, out.disposition);
    if (!rc) {
        printf("ABI_RESULT {\"prompt\":\"%s\",", (lp_id_hex(&out.prompt_id, hex), hex));
        lp_id_hex(&out.response_id, hex);
        printf("\"response\":\"%s\",\"ordinal\":%d,\"turns_before\":%d,", hex, out.ordinal, out.turns_before);
        lp_id_hex(&out.decision_id, hex);
        printf("\"decision\":\"%s\",", hex);
        printf("\"exhausted_reason\":%d,\"wall_us\":%llu,", (int)out.work.exhausted_reason,
               (unsigned long long)out.work.wall_us);
        printf("\"probes\":%llu,\"rows\":%llu,\"truncated\":%s,",
               (unsigned long long)out.work.db_probes, (unsigned long long)out.work.rows_scanned,
               out.work.truncated ? "true" : "false");
        lp_id_hex(&out.program_id, hex);
        printf("\"program\":\"%s\",\"steps\":[", hex);
        for (uint32_t i = 0; i < out.nsteps; i++) {
            lp_id_hex(&out.steps[i].entity_id, hex);
            printf("%s\"%s\"", i ? "," : "", hex);
        }
        printf("],\"shares\":{");
        for (uint32_t i = 0; i < out.nshares; i++) {
            lp_id_hex(&out.shares[i].witness, hex);
            printf("%s\"%s\":%d", i ? "," : "", hex, out.shares[i].share_bp);
        }
        puts("}}");
    }
    abi.turn_free(&out);
    abi.free_fn(h);
    return rc;
}

void test_abi_authority(const AbiVtable *abi, LpEngineHandle *h){
    assert(h != NULL);
    LpEngineAuthorityScope no_cap = { .capabilities = LP_CAP_NONE, .disposition = LP_DISPOSE_ALLOW };
    LpEngineTurnRequest treq = { .prompt = "hello", .read_only = 1, .authority = &no_cap };
    LpEngineTurnResponse tres = { 0 };
    assert(abi->turn(h, &treq, &tres) == 2 && tres.status_code == 2);
    abi->turn_free(&tres);

    LpEngineAuthorityScope refused = { .capabilities = LP_CAP_ALL, .disposition = LP_DISPOSE_REFUSE };
    treq.authority = &refused;
    assert(abi->turn(h, &treq, &tres) == 2 && tres.status_code == 2);
    abi->turn_free(&tres);

    LpEngineAuthorityScope empty_scope = { .capabilities = LP_CAP_ALL, .disposition = LP_DISPOSE_ALLOW, .scoped = 1, .nwitnesses = 0 };
    treq.authority = &empty_scope;
    assert(abi->turn(h, &treq, &tres) == 2 && tres.status_code == 2);
    abi->turn_free(&tres);

    LpEngineMoldRequest denied = { .out_path = "laplace_abi_denied.gguf", .authority = &empty_scope };
    LpEngineMoldResponse result = { 0 };
    assert(abi->mold_checkpoint(h, &denied, &result) == 2);
    assert(result.status_code == 2 && strstr(result.error, "empty witness allowlist"));
    printf("[PASS] Connected ABI rejects missing capability, refused execution and empty witness scope\n");
}


void test_abi_dll_offline(const AbiVtable *abi){
    /* init(NULL) selects the configured database. Exercise the disconnected
     * ABI directly and reserve initialized handles for the live tests. */
    LpEngineChessRequest creq = { .fen = "6k1/5ppp/8/8/8/8/5PPP/4R1K1 w - - 0 1", .variant = "Standard", .max_depth = 2 };
    int32_t cap,fan;
    assert(abi->chess_cap && lp_chess_trajectory_limits(&cap,&fan) && abi->chess_cap()==cap);
    LpEngineChessResponse cres = { 0 };
    int rc=abi->chess_play(NULL,&creq,&cres);
    if (rc || strcmp(cres.best_uci,"e1e8"))
        fprintf(stderr,"Disconnected chess rc=%d move=%s error=%s\n",rc,cres.best_uci,cres.error);
    assert(rc==0 && strcmp(cres.best_uci,"e1e8")==0);

    LpEngineMoldRequest mreq = { .out_path = "laplace_abi_disconnected.gguf", .model_name = "abi-test",
        .hidden_dim = 32, .n_layers = 2, .n_heads = 4 };
    LpEngineMoldResponse mres = { 0 };
    assert(abi->mold_checkpoint(NULL, &mreq, &mres) == 1);
    assert(mres.status_code == 1 && strstr(mres.error, "initialized engine handle"));
    printf("[PASS] Disconnected ABI chess and missing-handle export rejection\n");
}

void test_build_witness_file(File *f, const char *witness_name, const Ref (*triples)[4], const int *np, int nclaims,
                                    const char (*obs_texts)[128], int nobs){
    memset(f, 0, sizeof *f);
    Ref wref = text_ref(CTX[0], (const uint8_t *)witness_name, strlen(witness_name));
    f->path = witness_name;
    f->witness = wref;
    f->lineage = wref;
    f->has_lineage = 1;
    f->trust = 0.85;

    lp_vec(Ref) parts = { 0 };
    for (int i = 0; i < nclaims; i++) {
        Ref p[4];
        for (int k = 0; k < np[i]; k++) { p[k] = triples[i][k]; p[k].said = p[k].outcome = p[k].position = p[k].spare = 0; }
        Ref cl = said_claim(compose(p, (uint32_t)np[i], ref_above(p, (size_t)np[i])));
        cl.outcome = (uint8_t)lp_outcome_of(1.0, &cl.spare);
        cl.position = (uint32_t)(i + 1);
        Event ev = { .claim = cl.id, .witnessed = cl.id, .score = 1.0f, .enter_rating = 1500.0f,
                     .position = cl.position, .kind = EV_CLAIM, .run = 1 };
        ev_push(&f->ev, &ev);
        lp_push(&parts, cl);
    }
    for (int i = 0; i < nobs; i++) {
        Ref ob = text_ref(CTX[0], (const uint8_t *)obs_texts[i], strlen(obs_texts[i]));
        lp_push(&parts, ob);
    }
    Ref body = parts.n == 1 ? parts.v[0] : compose(parts.v, (uint32_t)parts.n, ref_above(parts.v, parts.n));
    lp_vec_free(&parts);
    Ref tr[2] = { said_metadata(wref), body };
    f->trunk = compose(tr, 2, ref_above(tr, 2));
    f->file = f->trunk;
    f->has_file = 1;
}

void test_cleanup_witnesses(PGconn *pg, const char *const *names, size_t nnames){
    lp_id *ids = malloc(sizeof(lp_id) * nnames);
    lp_id *records = malloc(sizeof(lp_id) * nnames);
    memset(ids, 0, sizeof(lp_id) * nnames);
    for (size_t i = 0; i < nnames; i++) {
        records[i] = text_ref(CTX[0], (const uint8_t *)names[i], strlen(names[i])).id;
    }
    if (db_ddl_begin_maintenance(pg) == 0) {
        Args fa = { 0 };
        arg_ids(&fa, ids, nnames);
        arg_ids(&fa, records, nnames);
        arg_bool(&fa, false);
        arg_null(&fa);
        PGresult *q = db_call(pg, LP_SQL_FORGET_WITNESSES, &fa);
        args_free(&fa); PQclear(q);
        db_tx(pg, LP_SQL_TX_COMMIT);
        db_ddl_end_maintenance(pg);
    }
    free(ids); free(records);
}

int test_resolve_exe(const char *exe, char *out, size_t cap){
    const char *path_env = getenv("PATH");
    if (!path_env || !*path_env) return 0;
    char sep = strchr(path_env, ';') ? ';' : ':';
    const char *p = path_env;
    while (*p) {
        const char *q = strchr(p, sep);
        size_t dlen = q ? (size_t)(q - p) : strlen(p);
        if (dlen > 0 && dlen + strlen(exe) + 6 < cap) {
            memcpy(out, p, dlen);
            if (out[dlen - 1] != '/' && out[dlen - 1] != '\\') out[dlen++] = '/';
            snprintf(out + dlen, cap - dlen, "%s", exe);
            os_slashes(out);
            if (os_exists(out) && !os_is_dir(out)) return 1;
        }
        p = q ? q + 1 : p + dlen;
    }
    return 0;
}


int test_live_curves(const char *db,char **words){
    State *st=calloc(1,sizeof *st);
    Firmware *fw=calloc(1,sizeof *fw);
    char err[512]={0};
    assert(st && fw && firmware_load_checked("program",FW_PULL,fw,err,sizeof err)==0);
    st->pg=db_read(db);
    st->rd=reader_new(st->pg);
    st->c=lp_text_new(T0);
    st->fw=fw;
    lp_id keys[3];
    for (int i=0;i<2;i++) assert(lp_text_id(st->c,words[i],strlen(words[i]),keys+i));
    keys[2]=keys[0];
    int nh=0;
    Hold *all=holds_capped_scoped(st->pg,keys,2,-1,0,2,NULL,0,0,NULL,&nh);
    lp_idmap *wanted=lp_idmap_new();
    for (int i=0;i<nh;i++){
        Hold *h=all+i;
        if (lp_is_internal_metadata_path(st->c,h->path,(size_t)h->path_len)) continue;
        size_t n=lp_path_ids(h->path,(size_t)h->path_len,NULL,0);
        lp_id *ids=lp_alloc(n*sizeof *ids);
        lp_path_ids(h->path,(size_t)h->path_len,ids,n);
        size_t after=0;
        for (size_t j=0;j<n;j++)
            if (lp_id_eq(ids+j,keys) || lp_id_eq(ids+j,keys+1)) after=j+1;
        for (size_t j=after;after && j<n;j++) if (lp_tier0_codepoint(T0,ids+j)<0){
            lp_idmap_put(wanted,&h->entity,NULL);
            break;
        }
        lp_free(ids);
    }
    holds_free(all,nh);
    Curve *curves=NULL;
    int count=shape_near(st,keys,3,&curves);
    assert(!st->path_error && !st->work.truncated);
    printf("per-key postings=%d eligible=%zu measured=%d\n",nh,lp_idmap_count(wanted),count);
    assert(count>0 && (size_t)count==lp_idmap_count(wanted));
    lp_idmap *seen=lp_idmap_new();
    for (int i=0;i<count;i++){
        bool fresh;
        lp_idmap_put(seen,&curves[i].id,&fresh);
        assert(fresh && lp_idmap_find(wanted,&curves[i].id)>=0 && isfinite(curves[i].d));
        free(curves[i].v);
    }
    free(curves);
    st->witness_scoped=1;
    assert(shape_near(st,keys,3,&curves)==0 && !curves);
    lp_idmap_free(seen); lp_idmap_free(wanted);
    reader_free(st->rd); PQfinish(st->pg); lp_text_free(st->c);
    free(st); free(fw);
    return 0;
}

int test_live_languages(const char *db,const char *word,char **langs){
    State *st=calloc(1,sizeof *st);
    Firmware *fw=calloc(1,sizeof *fw);
    char err[512]={0};
    assert(st && fw && firmware_load_checked("program",FW_PULL,fw,err,sizeof err)==0);
    st->pg=db_read(db);
    st->rd=reader_new(st->pg);
    st->c=lp_text_new(T0);
    st->fw=fw;
    lp_id id,lang;
    assert(lp_text_id(st->c,word,strlen(word),&id));
    st->lang=&lang;
    st->nlang=1;
    int widths[]={1,fw->fan};
    for (int i=0;i<2;i++){
        fw->fan=widths[i];
        for (int j=0;j<3;j++){
            assert(lp_text_id(st->c,langs[j],strlen(langs[j]),&lang));
            WordLanguage result[2]={0};
            lp_id keys[]={id,id};
            word_languages(st,keys,2,result);
            assert(!st->path_error && !st->work.truncated);
            for (int k=0;k<2;k++) assert(result[k].known && result[k].matches==(j<2));
            printf("%s %s fan=%d known=%d matches=%d\n",word,langs[j],fw->fan,result[0].known,result[0].matches);
        }
    }
    WordLanguage denied={0};
    st->witness_scoped=1;
    word_languages(st,&id,1,&denied);
    assert(!denied.known && !denied.matches);
    reader_free(st->rd); PQfinish(st->pg); lp_text_free(st->c); free(st); free(fw);
    return 0;
}

