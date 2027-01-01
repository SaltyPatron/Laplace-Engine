#include "test_common.h"
#include "db/handle_path.h"
#include "db/read_cache.h"
#include "chess/syzygy_position.h"
#include "chess/chess_cache.h"
#include "chess/chess_ooda.h"
#include "math/math_cache.h"

static void path_fixture(Reader *rd, const lp_id *id, const lp_id *ids, const uint64_t *m, size_t n){
    size_t len = lp_ewkb_runs(ids, m, n, NULL, 0);
    uint8_t *packed = malloc(len);
    assert(packed && lp_ewkb_runs(ids, m, n, packed, len) == len);
    lp_mask256 sent={{0,UINT64_C(1)<<63,UINT64_C(1),UINT64_C(1)<<47}}, got={0};
    reader_store_path(rd, id, lp_path_of(packed, len), sent);
    size_t count=0;
    reader_children(rd,id,&count,&got);
    assert(!memcmp(&got,&sent,sizeof sent));
    free(packed);
}

static void test_handle_arithmetic(void){
    Reader *rd = reader_new(NULL);
    Ids path = {0};
    lp_id pair[2], sub;
    lp_id_codepoint(0x0661, pair);
    lp_id_codepoint(0x0662, pair+1);
    lp_id_compose(pair, 2, &sub);
    uint64_t run[] = {1,1};
    path_fixture(rd, &sub, pair, run, 2);
    lp_id fields[] = {sub,sub,sub,sub}, root;
    lp_id_compose(fields, 4, &root);
    /* Two occurrences of a composition followed by non-text annotations. */
    uint64_t m[] = {2,lp_m_full(1,LP_SAID_CLAIM,0,0),lp_m_full(1,LP_SAID_VOICE,0,0)};
    path_fixture(rd, &root, fields, m, 3);
    assert(!lp_handle_scalars(rd, &root, 3, &path) && !path.n);
    assert(lp_handle_scalars(rd, &root, 4, &path) && path.n == 4);
    for (size_t i = 0; i < path.n; i++) assert(lp_id_eq(&path.v[i], &pair[i%2]));
    char syntax[32];
    lp_id unit;
    assert(lp_apply_number(&path, syntax, sizeof syntax, &unit));
    assert(!strcmp(syntax,"1212") && lp_id_eq(&unit,&(lp_id){{0}}));
    assert(!lp_apply_number(&path, syntax, 4, &unit));
    const char *examples[] = {" -1,203.5 mW", "+4 MW", "12 m per second", "no", "3\tkg\n"};
    lp_id units[2];
    for (size_t i = 0; i < sizeof examples/sizeof *examples; i++) {
        path.n = 0;
        for (const char *p = examples[i]; *p; p++) {
            lp_id atom;
            lp_id_codepoint((unsigned char)*p, &atom);
            lp_push(&path, atom);
        }
        assert(lp_apply_number(&path, syntax, sizeof syntax, &unit) == (i < 2));
        if (i < 2) {
            assert(!strcmp(syntax, i ? "+4" : "-1203.5"));
            units[i] = unit;
        }
    }
    assert(!lp_id_eq(units,units+1));
    lp_id unknown;
    lp_id_compose(fields,3,&unknown);
    assert(!lp_handle_scalars(rd, &unknown, SIZE_MAX, &path) && !path.n);
    assert(!reader_trips(rd) && !reader_render_trips(rd));
    lp_vec_free(&path);
    reader_free(rd);
}

static void collect_segment(void *ctx, size_t off, size_t len, const lp_ref *v){
    (void)off; (void)len;
    Ids *segments = ctx;
    lp_push(segments, v->id);
}

static void test_handle_segments(void){
    Reader *rd = reader_new(NULL);
    lp_text *ctx = lp_text_new(T0);
    Ids expected = {0}, actual = {0};
    const char *cases[] = {
        "alpha alpha beta; alpha alpha beta.", "a,b:7 1,234.56 don't", "ababcde",
        "e\u0301lan, \U0001F680 \u4E2D\u6587\u5206\u8BCD", "\u65E5\u672C\u8A9E\u306E\u6587\u7AE0",
        "\u0E20\u0E32\u0E29\u0E32\u0E44\u0E17\u0E22", "\u0915\u094D\u0937\u092E\u093E",
        "a  b  c \n\n x. y.", "ab_ab:foo/bar!", "ab\u200Ccd \u0915\u094D\u200D\u0937\u092E\u093E",
        "\U0001F469\u200D\U0001F4BB works", "l\u2019arbre 12:01 \u0623\u064E\u0647\u0652\u0644\u064B\u0627"
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        const uint8_t *s = (const uint8_t *)cases[i];
        size_t len = strlen(cases[i]);
        expected.n = 0;
        lp_ref root = lp_text_segments(ctx,s,len,collect_segment,&expected);
        lp_ref cached = reader_cache_input(rd,ctx,s,len);
        assert(lp_id_eq(&root.id,&cached.id));
        assert(lp_handle_segments(rd,&root.id,&actual));
        if (actual.n != expected.n || memcmp(actual.v,expected.v,actual.n*sizeof(lp_id))) {
            fprintf(stderr,"path segment mismatch on input %zu: actual %zu expected %zu\n",i,actual.n,expected.n);
            assert(0);
        }
    }
    assert(!reader_trips(rd) && !reader_render_trips(rd));
    puts("[PASS] Cached UAX segment identities, Unicode digits, repeated and hidden occurrences without I/O");
    lp_vec_free(&expected);
    lp_vec_free(&actual);
    lp_text_free(ctx);
    reader_free(rd);
}

static void test_local_refs(void){
    if (os_exists(chess_cache_path()) || getenv("LAPLACE_CHESS")) {
        const lp_perfcache *pc=chess_cache();
        assert(pc);
        const lp_section *squares=lp_perfcache_section(pc,"square");
        assert(squares && squares->count==64);
        for (int i=0;i<64;i++) {
            lp_id square;
            lp_chess_id_square(i,&square);
            Ref first={0},preview={0};
            const lp_tier0_record *dense=lp_perfcache_at(pc,squares,(uint32_t)i);
            assert(dense && lp_id_eq(&square,&dense->id));
            assert(chess_cache_ref(&square,&first) && lp_id_eq(&first.id,&square));
            assert(first.tier==dense->pad && !memcmp(first.c.m,dense->m,sizeof first.c.m));
            /* Dense access does not authorize pruning a preview's child path. */
            assert(!chess_cache_admitted(&square) && !chess_square(i,&preview));
        }
    }
    if (os_exists(math_cache_path()) || getenv("LAPLACE_MATH_CACHE")) {
        const lp_perfcache *math=math_cache_map();
        assert(math && math->nrec);
        const lp_tier0_record *record=NULL;
        for (size_t i=0;i<math->nrec;i++) if (math->rec[i].pad) { record=math->rec+i; break; }
        assert(record);
        int ok=0;
        Ref ref=ref_of_id(&record->id,&ok);
        assert(ok && lp_id_eq(&ref.id,&record->id) && ref.tier==record->pad);
        assert(!memcmp(ref.c.m,record->m,sizeof ref.c.m) && !math_cache_admitted(&record->id));
    }
}

static void test_highway_codes(Firmware *fw){
    Lexicalization lx;
    assert(lexicalization_of(CTX[0],fw,&lx) && lx.aliases);
    const lp_highway *hw=lp_highway_map(NULL);
    const lp_bank *bank=lp_role_bank(hw,fw);
    assert(bank && bank->flags && bank->list && fw->nrole>1);
    int64_t slot=lp_highway_slot(hw,bank->list,&fw->id.role[0]);
    lp_mask mask=0;
    assert(slot>=0 && lp_mask_put(&mask,bank,(uint32_t)slot));
    assert(lp_mask_role(hw,bank,fw,mask)==0);
    double weight=-1;
    uint8_t word=1;
    uint64_t trips=0;
    roles_of(NULL,fw,&fw->id.role[0],&word,&mask,1,&weight,NULL,NULL,NULL,&trips);
    assert(!trips && weight==fw->role[0]);
    assert(lp_mask_put(&mask,bank,(uint32_t)((slot+1)%bank->list->count)));
    assert(lp_mask_role(hw,bank,fw,mask)<0);
    const char *spellings[]={"eng","en","fra","fre","fr","not-a-language-code"};
    lp_id code[6];
    for (size_t i=0;i<6;i++) assert(lp_text_id(CTX[0],spellings[i],strlen(spellings[i]),code+i));
    for (size_t i=0;i<6;i++) {
        lp_idmap *codes=lp_idmap_new();
        lp_idmap_put(codes,code+i,NULL);
        int probes=0;
        lp_language_codes(NULL,&lx,codes,fw->k,&probes,NULL,0,0);
        assert(!probes && lp_idmap_count(codes)==(i<2 ? 2 : i<5 ? 3 : 1));
        for (size_t j=0;j<6;j++)
            assert((lp_idmap_find(codes,code+j)>=0)==((i<2 && j<2) || (i>=2 && i<5 && j>=2 && j<5) || i==j));
        lp_idmap_clear(codes);
        lp_idmap_put(codes,code+i,NULL);
        lp_language_codes(NULL,&lx,codes,fw->k,&probes,NULL,0,1);
        assert(!probes && lp_idmap_count(codes)==1);
        lp_idmap_free(codes);
    }
}

void test_firmware_suite(void){
    test_local_refs();
    test_handle_arithmetic();
    test_handle_segments();
    InternalFirmware image;
    char error[192];
    assert(!lp_internal_load(CTX[0],&image,error,sizeof error));
    assert(image.count==LP_INTERNAL_COUNT && image.split>0 && image.expand_end>=image.split);
    assert(image.code[0].op==LP_OP_RESOLVE && image.code[1].op==LP_OP_APPLY);
    assert(image.code[image.count-1].op==LP_OP_WITNESS);
    assert(image.notation[0]==0 && image.definition[0]==0);
    assert(image.has_envelope==1 && image.env.fan_pull==4096 && image.env.hops==8 && image.env.deduce_pivot==512);
    const char *cases[]={
        "internal 1\nCOUPLE always\nBIND always\nCOVER always\nATTEND always\nCONTEXT unresolved\nWALK unresolved\n",
        "internal 1\nATTEND always\n",
        "internal 1\nCOUPLE always\nCOUPLE always\n",
        "internal 1\nCOUPLE maybe\n",
        "internal 1\nCOUPLE always extra\n",
        "internal 1\nCOUPLE always\nBIND always\nCOVER always\nATTEND always\nJOIN unresolved\n",
        "internal 2\nCOUPLE always\n",
        "internal 1\nUNKNOWN always\n",
        "internal 1\nCOUPLE always\nBIND always\nCOVER always\n",
        "internal 1\nCOUPLE always\nRESOLVE always\nBIND always\nCOVER always\nATTEND always\n",
        "for pull\ntake segment\n"
    };
    for (size_t i=0;i<sizeof cases/sizeof *cases;i++) {
        int rc=lp_internal_decode((const uint8_t *)cases[i],strlen(cases[i]),&image,error,sizeof error);
        if (!i) assert(!rc && image.code[4].op==LP_OP_CONTEXT && image.code[5].op==LP_OP_WALK);
        else assert(rc && error[0] && !image.count);
    }

    const char *root = laplace_recipes();
    char fdir[4200];
    snprintf(fdir, sizeof fdir, "%s/../firmware", root);

    static const struct { const char *name; int min_ooda, tie, shape; } CASES[] = {
        { "program.firmware",      1, FW_TIE_FIRST, FW_FRECHET },
        { "coding.firmware",       3, FW_TIE_FIRST, FW_FRECHET },
        { "deductive.firmware",    2, FW_TIE_ASK,   FW_FRECHET },
        { "inductive.firmware",    1, FW_TIE_FIRST, FW_DTW },
        { "abductive.firmware",    2, FW_TIE_ASK,   FW_OUTLIERS },
        { "constructive.firmware", 1, FW_TIE_DRAW,  FW_FRECHET },
        { "critical.firmware",     2, FW_TIE_ASK,   FW_FRECHET },
        { "executive.firmware",    2, FW_TIE_FIRST, FW_FRECHET },
        { "adversarial.firmware",  2, FW_TIE_ASK,   FW_FRECHET },
        { "proof.firmware",        2, FW_TIE_ASK,   FW_FRECHET },
    };

    for (size_t i = 0; i < sizeof CASES / sizeof CASES[0]; i++) {
        char path[4300], err[512] = "";
        snprintf(path, sizeof path, "%s/%s", fdir, CASES[i].name);
        Firmware fw = { 0 };
        int rc = firmware_load_checked(path, FW_PULL, &fw, err, sizeof err);
        assert(rc == 0 && err[0] == 0);
        assert(fw.id.ready == 1);
        assert(fw.ooda_rounds == CASES[i].min_ooda);
        assert(fw.tie == CASES[i].tie);
        assert(fw.shape == CASES[i].shape);
        assert(fw.nearest<0 && fw.walk_fan==0);
        assert(fw.multi_tier == 1);
        if (!i) test_highway_codes(&fw);
        assert(fw.combine_clauses == 1);
        assert(fw.nrole_frame >= 5 && ((fw.nrole_frame - 3) % 2) == 0);
        assert(fw.nrole_pred_class >= 15 && (fw.nrole_pred_class % 3) == 0);
        for (int rf = 0; rf < fw.nrole_frame; rf++)
            assert(!lp_id_eq(&fw.role_frame_ids[rf], &(lp_id){{0}}));
        assert(firmware_load_checked(path,FW_SEARCH,&fw,err,sizeof err)==0);
        assert(fw.fan==0);
    }

    {
        Firmware short_fw = { 0 };
        char short_err[512] = "";
        assert(firmware_load_checked("deductive", FW_PULL, &short_fw, short_err, sizeof short_err) == 0 && short_err[0] == 0);
        assert(short_fw.id.ready == 1);
    }

    char chess_fw[4300];
    snprintf(chess_fw, sizeof chess_fw, "%s/chess.firmware", fdir);
    assert(lp_chess_laws_load(chess_fw) >= 2);
    LpChessSearchPolicy pol = lp_chess_search_policy();
    assert(pol.max_depth > 0 && pol.max_nodes > 0 && pol.max_wall_us > 0);
    int32_t cap,fan;
    assert(lp_chess_trajectory_limits(&cap,&fan) && cap==200000 && fan==24);
    assert(pol.eval_scale == 0.0 && pol.knn_k == 12 && pol.frechet_weight == 100);
    printf("[PASS] Shipped 10-firmware suite & chess search policy validated offline (eval_scale=%.1f, knn_k=%d, frechet=%d)\n",
           pol.eval_scale, pol.knn_k, pol.frechet_weight);
}

typedef struct { lp_id id; double pt[4]; } StarNode;
static int star_graph_search(const StarNode *nodes, const int (*edges)[4], const int *deg, int n_nodes,
                             int start_idx, int goal_idx, double lam, int use_h,
                             double *cost_out, lp_id *order_out, int *n_exp_out){
    lp_frontier *fr = lp_frontier_new();
    double h0 = use_h ? lam * (lp_angle4(nodes[start_idx].pt, nodes[goal_idx].pt) / 3.14159265358979323846) : 0.0;
    lp_frontier_reach(fr, &nodes[start_idx].id, NULL, NULL, 0.0, h0, 0);
    int nexp = 0; double gcost = -1.0;
    const lp_reached *cur;
    while ((cur = lp_frontier_next(fr)) != NULL) {
        order_out[nexp++] = cur->id;
        int u = -1;
        for (int i = 0; i < n_nodes; i++) if (lp_id_eq(&nodes[i].id, &cur->id)) { u = i; break; }
        if (u == goal_idx) { gcost = cur->cost; break; }
        for (int ei = 0; u >= 0 && ei < deg[u]; ei++) {
            int v = edges[u][ei];
            double ang = use_h ? lp_angle4(nodes[v].pt, nodes[goal_idx].pt) : 0.0;
            if (ang > 3.14159265358979323846) ang = 3.14159265358979323846;
            double hv = use_h ? lam * (ang / 3.14159265358979323846) : 0.0;
            lp_frontier_reach(fr, &nodes[v].id, &nodes[u].id, &nodes[u].id, cur->cost + lam, hv, cur->hops + 1);
        }
    }
    lp_frontier_free(fr);
    *cost_out = gcost; *n_exp_out = nexp;
    return gcost >= 0.0;
}

void test_astar_heuristic(void){
    double ga[4] = { 1.0, 0.0, 0.0, 0.0 };
    double gb[4] = { 0.0, 1.0, 0.0, 0.0 };
    double ang_same = lp_angle4(ga, ga);
    double ang_orth = lp_angle4(ga, gb);
    double lam = 0.05;
    double h_same = lam * (ang_same / 3.14159265358979323846);
    double h_orth = lam * (ang_orth / 3.14159265358979323846);
    assert(h_same >= 0.0 && h_same < 1e-9);
    assert(h_orth > 0.0 && h_orth <= lam);

    lp_id a, b, g;
    lp_id_codepoint('a', &a);
    lp_id_codepoint('b', &b);
    lp_id_codepoint('g', &g);
    lp_frontier *fr = lp_frontier_new();
    assert(lp_frontier_reach(fr, &b, &a, &a, 0.05, h_orth, 1));
    assert(lp_frontier_reach(fr, &g, &a, &a, 0.05, h_same, 1));
    const lp_reached *first = lp_frontier_next(fr);
    assert(first && lp_id_eq(&first->id, &g));
    lp_frontier_free(fr);

    /* Multi-hop S^3 graph: start(0)->1->2->goal(3) vs 18 off-axis decoy branches at equal edge cost */
    StarNode nodes[22]; int edges[22][4]; int deg[22];
    memset(edges, 0, sizeof edges); memset(deg, 0, sizeof deg);
    static const double goal_pts[4][4] = {
        { 1.0, 0.0, 0.0, 0.0 },
        { 0.8660254037844386, 0.5, 0.0, 0.0 },
        { 0.5, 0.8660254037844386, 0.0, 0.0 },
        { 0.0, 1.0, 0.0, 0.0 }
    };
    for (int i = 0; i < 4; i++) {
        lp_id_codepoint((uint32_t)(0x40 + i), &nodes[i].id);
        memcpy(nodes[i].pt, goal_pts[i], sizeof goal_pts[i]);
    }
    /* Add off-axis decoy branches BEFORE the goal branch so deterministic
     * insertion-index tie-breaking cannot let uniform-cost search hit the goal
     * before depth-3 decoys by edge-order coincidence. */
    for (int d = 0; d < 18; d++) {
        int idx = 4 + d;
        lp_id_codepoint((uint32_t)(0x50 + d), &nodes[idx].id);
        double theta = 0.4 + 0.1 * d;
        nodes[idx].pt[0] = cos(theta); nodes[idx].pt[1] = 0.0;
        nodes[idx].pt[2] = sin(theta); nodes[idx].pt[3] = 0.0;
        if (d < 3) edges[0][deg[0]++] = idx;
        else { int p = 4 + (d - 3) % 12; if (deg[p] < 4) edges[p][deg[p]++] = idx; }
    }
    edges[0][deg[0]++] = 1; edges[1][deg[1]++] = 2; edges[2][deg[2]++] = 3;
    double cost_u = 0.0, cost_a1 = 0.0, cost_a2 = 0.0;
    lp_id ord_u[22], ord_a1[22], ord_a2[22];
    int n_u = 0, n_a1 = 0, n_a2 = 0;
    assert(star_graph_search(nodes, edges, deg, 22, 0, 3, lam, 0, &cost_u, ord_u, &n_u));
    assert(star_graph_search(nodes, edges, deg, 22, 0, 3, lam, 1, &cost_a1, ord_a1, &n_a1));
    assert(star_graph_search(nodes, edges, deg, 22, 0, 3, lam, 1, &cost_a2, ord_a2, &n_a2));
    assert(fabs(cost_a1 - cost_u) < 1e-9);
    assert(n_a1 < n_u && n_a1 == n_a2);
    for (int i = 0; i < n_a1; i++) assert(lp_id_eq(&ord_a1[i], &ord_a2[i]));
    printf("[PASS] 4D angle4 A* admissibility, deterministic tie-breaking, & node-visit reduction (%d -> %d) verified\n", n_u, n_a1);
}

void test_witness_attribution(void){
    lp_id c1, w1, w2, w3;
    lp_id_codepoint('c', &c1);
    lp_id_codepoint('x', &w1);
    lp_id_codepoint('y', &w2);
    lp_id_codepoint('z', &w3);

    Attested att[4] = {
        { .claim = c1, .trunk = w1, .games = 10.0, .tokens = 10.0, .score = 9.0, .position = 1, .trust = 0.80, .witness = 1 },
        { .claim = c1, .trunk = w1, .games = 10.0, .tokens = 10.0, .score = 9.0, .position = 2, .trust = 0.80, .witness = 1 },
        { .claim = c1, .trunk = w2, .games = 8.0,  .tokens = 8.0,  .score = 7.0, .position = 1, .trust = 0.50, .witness = 1 },
        { .claim = c1, .trunk = w3, .games = 6.0,  .tokens = 6.0,  .score = 6.0, .position = 1, .trust = 0.90, .witness = 1 }
    };
    LpWitnessShare shares[8];
    int zero = witness_attribution_bp(att, 4, NULL, 0, 1, shares, 8);
    assert(zero == 0); /* Fail closed on empty allowlist */

    lp_id allow[2] = { w1, w2 };
    int n = witness_attribution_bp(att, 4, allow, 2, 1, shares, 8);
    assert(n == 2);
    int32_t sum_bp = 0;
    for (int i = 0; i < n; i++) {
        assert(lp_id_eq(&shares[i].witness, &w1) || lp_id_eq(&shares[i].witness, &w2));
        sum_bp += shares[i].share_bp;
    }
    assert(sum_bp == 10000);
    printf("[PASS] Fisher witness attribution (lineage dedup, fail-closed scope, sum_bp == 10000)\n");
}

static void test_flat_chess_positions(void){
    static const char *fen[] = {
        "8/4P3/8/3k4/8/8/8/4K3 w - - 0 1",
        "8/8/8/3k4/8/8/2R5/K3N3 b - - 0 1",
        "4k3/8/8/2Pp4/8/8/8/3RK3 w - d6 0 1",
        "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1"
    };
    SyzygyDecoder d;
    syzygy_decoder_init(&d);
    for (size_t i=0; i<sizeof fen/sizeof *fen; i++) {
        Bd b, decoded;
        assert(lp_chess_board_fen(&b,fen[i],strlen(fen[i]),0));
        lp_id id, k[67];
        lp_chess_id_position(&b,&id);
        size_t n=0;
        for (int s=0; s<64; s++) if (b.sq[s]) lp_chess_id_piece_square(b.sq[s],s,&k[n++]);
        lp_id_codepoint(b.side?'b':'w',&k[n++]);
        lp_chess_id_castling(lp_chess_castle_mask(&b,0),lp_chess_castle_mask(&b,1),&k[n++]);
        lp_chess_id_en_passant(b.ep,&k[n++]);
        assert(syzygy_position(&d,&id,k,n,0,NULL));
        if (b.rights[0]) {
            assert(!syzygy_position(&d,&id,k,n,32,&decoded));
            continue;
        }
        assert(syzygy_position(&d,&id,k,n,5,&decoded));
        assert(decoded.side==b.side && decoded.ep==b.ep && !memcmp(b.sq,decoded.sq,sizeof b.sq));
        assert(!syzygy_position(&d,&id,k,n,(int)n-4,&decoded));
        assert(!syzygy_position(&d,&id,k,4,5,&decoded));
        assert(!syzygy_position(&d,&k[0],k,n,5,&decoded));
        k[0]=k[1];
        assert(!syzygy_position(&d,&id,k,n,5,&decoded));
    }
    syzygy_decoder_free(&d);
}

void test_chess_search_offline(void){
    test_flat_chess_positions();
    /* The position field is independently verifiable. A user prompt or
     * observed attachment with identical bytes must never set a board. */
    {
        Bd b, recovered;
        lp_chess_board_start(&b);
        Mv moves[LP_CHESS_MOVES];
        int n=lp_chess_gen(&b,moves);
        int selected=lp_chess_san_match(&b,"e4",2,moves,n);
        assert(selected>=0);
        lp_chess_make(&b,moves+selected);
        char fen[LP_CHESS_FEN],hex[33],msg[512];
        lp_id id,root,got;
        lp_chess_id_position(&b,&id); lp_id_hex(&id,hex);
        lp_chess_fen_of(&b,fen);
        snprintf(msg,sizeof msg,"| FEN: %s | %s | form: ...",fen,hex);
        FrameInput h={0};
        assert(lp_program_frame_message(CTX[0],&h.words,&h.parents,(const uint8_t *)msg,strlen(msg),0,&root)>0);
        assert(lp_chess_history_board(CTX[0],&h,&recovered)==0);
        for (size_t i=0;i<h.words.n;i++){
            h.words.v[i].assistant=1;
            h.words.v[i].ring=LP_RING_OBSERVED;
        }
        assert(lp_chess_history_board(CTX[0],&h,&recovered)==0);
        for (size_t i=0;i<h.words.n;i++) h.words.v[i].ring=LP_RING_USER;
        assert(lp_chess_history_board(CTX[0],&h,&recovered)==1);
        lp_chess_id_position(&recovered,&got);
        assert(lp_id_eq(&got,&id));
        /* The stored projection has no pointers into the emitted text.
         * Reuse exactly the UAX scalar index populated by admission. */
        struct LpHistoryIndex *cache=NULL;
        State *st=calloc(1,sizeof *st);
        Firmware *policy=calloc(1,sizeof *policy);
        st->c=CTX[0];
        st->rd=reader_new(NULL);
        st->fw=policy;
        LpForwardRequest request={.history_index=&cache,.prompt_text=(const uint8_t *)"e4",.prompt_len=2};
        assert(lp_text_id(st->c,"e4",2,&st->prompt));
        lp_program_history_admit(st,&request,root,msg,strlen(msg));
        lp_push(&st->disc,st->prompt);
        lp_push(&st->disc,root);
        st->stored_count=2;
        FrameInput indexed={0};
        assert(lp_program_history_input(st,&request,&indexed)==1);
        assert(indexed.reused==2 && !indexed.rebuilt && !st->work.db_probes);
        for (size_t i=0;i<indexed.words.n;i++) assert(!indexed.words.v[i].bytes);
        assert(lp_chess_history_board(st->c,&indexed,&recovered)==1);
        lp_chess_id_position(&recovered,&got);
        assert(lp_id_eq(&got,&id));
        lp_program_frame_input_free(&indexed);
        lp_program_history_free(cache);
        lp_vec_free(&st->disc);
        reader_free(st->rd);
        free(policy); free(st);
        char *p=strstr(msg,hex);
        assert(p);
        *p=*p=='0'?'1':'0';
        assert(lp_chess_history_board(CTX[0],&h,&recovered)==-1);
        lp_program_frame_input_free(&h);
    }
    LpChessSearchPolicy pol = {
        .max_depth = 3, .quiesce_depth = 2, .max_nodes = 50000,
        .max_wall_us = 200000, .syzygy_pieces = 0, .book_weight = 0, .eval_scale = 1.0
    };
    LpChessSearchResult res = { 0 };
    assert(lp_chess_search(NULL, "6k1/5ppp/8/8/8/8/5PPP/4R1K1 w - - 0 1", "Standard", NULL, 0, 0, &pol, &res) == 0);
    assert(strcmp(res.best_uci, "e1e8") == 0);

    memset(&res, 0, sizeof res);
    assert(lp_chess_search(NULL, "8/8/8/8/8/3K4/8/7k w - - 0 1", "King of the Hill", NULL, 0, 0, &pol, &res) == 0);
    assert(strstr("d4 d5 e4 e5", res.best_uci + 2) != NULL || res.score_cp >= 20000);

    memset(&res, 0, sizeof res);
    assert(lp_chess_search(NULL, "4k3/8/8/8/8/8/8/3QK3 w - - 0 1 +2+0", "Three-check", NULL, 0, 0, &pol, &res) == 0);
    assert(strchr(res.best_san, '+') != NULL || strchr(res.best_san, '#') != NULL);

    memset(&res, 0, sizeof res);
    assert(lp_chess_search(NULL, "4k3/8/8/8/8/8/8/4K3[Q] w - - 0 1", "Crazyhouse", NULL, 0, 0, &pol, &res) == 0);
    assert(res.best_uci[0] != 0);

    LpChessSearchPolicy tiny = pol;
    tiny.max_depth = 6; tiny.max_nodes = 32;
    memset(&res, 0, sizeof res);
    assert(lp_chess_search(NULL, "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1", "Standard", NULL, 0, 0, &tiny, &res) == 0);
    assert(res.best_uci[0] != 0 && res.nodes_searched <= 128);
    assert(res.nodes_searched <= tiny.max_nodes && res.depth_reached>0);
    assert(res.npv && !strcmp(res.pv[0],res.best_uci));
    printf("[PASS] Coarse C chess search offline (Standard mate-in-1, KotH, Three-check, Crazyhouse, budget cap)\n");
}

void test_ooda_ast_offline(void){
    const char *src0 = "int f(void) { return 41; }\n";
    Ref root0 = { 0 }; Ref *nodes = NULL; uint32_t *sb = NULL, *eb = NULL; size_t nn = 0;
    assert(lp_ooda_decompose_ast(src0, strlen(src0), "c", &root0, &nodes, &sb, &eb, &nn) == 0);
    assert(nn > 0);
    const char *pos41 = strstr(src0, "41");
    assert(pos41 != NULL);
    uint32_t s41 = (uint32_t)(pos41 - src0);
    char *patched = NULL; size_t plen = 0;
    assert(lp_ooda_splice(src0, strlen(src0), s41, s41 + 2u, "42", 2u, &patched, &plen) == 0);
    assert(strcmp(patched, "int f(void) { return 42; }\n") == 0);
    free(patched); free(nodes); free(sb); free(eb);

    /* Same multiset and centroid, different branch order. The exact
     * repeated sequence must beat a permutation with no testimony. */
    Ref a = lp_ref_atom(T0, 'a'), b = lp_ref_atom(T0, 'b');
    Ref branches[] = {a,b,a, a,a,b, a,b,a};
    LpOodaCurve curves[] = {{.count=3}, {.start=3,.count=3}, {.start=6,.count=3}};
    size_t pick = 0;
    LpOodaRequest local = {.read_only=1};
    assert(lp_ooda_rank_curves(NULL,&local,branches,9,curves,3,&pick) == 0);
    assert(pick == 2 && curves[1].frechet > 0 && curves[1].edits > 0);
    assert(curves[pick].frechet == 0 && curves[pick].edits == 0 && curves[pick].loss_change == 0);
    assert(lp_ooda_rank_curves(NULL,&local,branches,8,curves,3,&pick) < 0);
    const char *typo = "int alpha; int alphi;\nint f(void) { return alphx; }\n";
    uint32_t use = (uint32_t)(strstr(typo, "alphx") - typo);
    patched = NULL;
    assert(lp_ooda_synthesize_delta(NULL,&local,"c",typo,strlen(typo),NULL,use,use+5,
                                    NULL,0,&patched,&plen) == 0);
    assert(plen == strlen(typo) && (!memcmp(patched+use,"alpha",5) || !memcmp(patched+use,"alphi",5)));
    free(patched);

    /* Exercise the parser at the end of a real translation unit, after
     * enough declarations and nesting to force the storage to grow. */
    lp_buf unit = {0};
    for (int i = 0; i < 180; i++) lp_buf_fmt(&unit, "int variable_%d;\n", i);
    const char *symbol = "last_declaration_with_a_long_source_spelling_beyond_the_old_local_symbol_buffer";
    lp_buf_fmt(&unit, "int %s;\nint lookup(void) { return ", symbol);
    for (int i = 0; i < 24; i++) lp_buf_byte(&unit, '(');
    size_t at = unit.n;
    lp_buf_cstr(&unit, symbol);
    for (int i = 0; i < 24; i++) lp_buf_byte(&unit, ')');
    lp_buf_cstr(&unit, "; }\n");
    size_t unit_len = unit.n;
    char *complete = lp_buf_take(&unit);
    Ref whole = {0};
    assert(lp_ooda_decompose_ast(complete, unit_len, "c", &whole, &nodes, &sb, &eb, &nn) == 0);
    int reached = 0;
    for (size_t k = 0; k < nn; k++)
        if (sb[k] == at && eb[k] == at + strlen(symbol)) reached++;
    assert(reached == 1);
    free(nodes); free(sb); free(eb);

    /* Opt into a real compiler when running the toolchain checks. Both
     * the final argument and the failing identifier must reach it intact. */
    const char *cc = getenv("LAPLACE_OODA_TEST_CC");
    if (cc && *cc) {
        lp_buf command = {0};
        lp_buf_fmt(&command, "\"%s\" -fsyntax-only", cc);
        for (int i = 0; i < 112; i++)
            lp_buf_fmt(&command, " -DVERIFY_ARGUMENT_POSITION_%d=1", i);
        lp_buf_cstr(&command, " {file}");
        char *verify = lp_buf_take(&command);
        char *broken = strdup(complete);
        broken[at + strlen(symbol) - 1] = 'x';
        LpOodaRequest repair = { .code_text = broken, .code_len = unit_len, .lang = "c",
            .verify_cmd = verify, .max_rounds = 2, .read_only = 1, .verify_timeout_s = 30 };
        LpOodaResult checked = {0};
        int result = lp_ooda_run(&repair, &checked);
        if (result || !checked.verified) fprintf(stderr, "Verifier: %s\n%s\n",
            checked.disposition, checked.verifier_log ? checked.verifier_log : "");
        assert(result == 0 && checked.verified && checked.rounds_run == 2);
        assert(checked.patched_len == unit_len && !memcmp(checked.patched_code, complete, unit_len));
        assert(lp_id_eq(&checked.patched_id, &whole.id));
        lp_ooda_result_free(&checked);
        lp_free(verify);
        free(broken);
        puts("Verified late declaration and complete argument list with compiler");
    }
    lp_free(complete);

    LpOodaRequest req = {
        .code_text = src0, .code_len = strlen(src0), .lang = "c",
        .verify_cmd = NULL, .read_only = 1
    };
    LpOodaResult res = { 0 };
    assert(lp_ooda_run(&req, &res) == 0);
    assert(res.unverified_by_toolchain == 1 && res.verified == 0);
    lp_ooda_result_free(&res);

    /* Fail loud when write_file or active repair rounds are requested without verify_cmd */
    LpOodaRequest bad_req = {
        .code_text = src0, .code_len = strlen(src0), .lang = "c",
        .verify_cmd = NULL, .write_file = 1, .max_rounds = 2, .read_only = 0
    };
    LpOodaResult bad_res = { 0 };
    assert(lp_ooda_run(&bad_req, &bad_res) != 0);
    assert(bad_res.verified == 0 && bad_res.exit_code != 0);
    lp_ooda_result_free(&bad_res);

    /* Generalized multi-language AST decomposition (Python) + QR/Gram-Schmidt residual novelty */
    const char *py_src = "def calc_total(items):\n    return sum(items)\n";
    Ref py_root = { 0 }; Ref *py_nodes = NULL; uint32_t *py_sb = NULL, *py_eb = NULL; size_t py_nn = 0;
    assert(lp_ooda_decompose_ast(py_src, strlen(py_src), "python", &py_root, &py_nodes, &py_sb, &py_eb, &py_nn) == 0);
    assert(py_nn > 0);
    free(py_nodes); free(py_sb); free(py_eb);

    double basis[LP_OODA_VEC_DIM] = { 0 };
    double cands[2 * LP_OODA_VEC_DIM] = { 0 };
    double qres[2] = { 0 };
    basis[0] = 3.0; basis[1] = 4.0;
    cands[0] = 6.0; cands[1] = 8.0;                 /* collinear with basis -> residual 0 */
    cands[LP_OODA_VEC_DIM + 2] = 5.0;               /* orthogonal to basis -> residual 1 */
    assert(lp_ooda_qr_residuals(basis, 1u, cands, 2u, LP_OODA_VEC_DIM, qres) == 0);
    assert(qres[0] < 1e-9 && fabs(qres[1] - 1.0) < 1e-9);

    printf("[PASS] OODA AST multi-lang decompose/splice, QR residuals, & fail-loud verify_cmd contract offline\n");
}


void test_forward_unicode_and_multiclause(void){
    /* 1. Language-agnostic clause joining: CJK/Japanese must never get bogus Latin spaces or ASCII dots */
    char *out = calloc(1, 1); size_t outn = 0;
    lp_program_append_out(&out, &outn, "\xE6\x9D\xB1\xE4\xBA\xAC", 0, 1); /* 東京 */
    lp_program_append_out(&out, &outn, "\xE4\xBA\xBA\xE5\x8F\xA3", 0, 1); /* 人口 */
    assert(strcmp(out, "\xE6\x9D\xB1\xE4\xBA\xAC\xE4\xBA\xBA\xE5\x8F\xA3") == 0);
    free(out);

    /* 2. Unicode terminal punctuation (。) and non-ASCII uppercase (Ü, Р) */
    out = calloc(1, 1); outn = 0;
    lp_program_append_out(&out, &outn, "\xE6\x9D\xB1\xE4\xBA\xAC\xE3\x80\x82", 0, 1); /* 東京。 */
    lp_program_append_out(&out, &outn, "\xE6\x97\xA5\xE6\x9C\xAC", 0, 1);             /* 日本 */
    assert(strcmp(out, "\xE6\x9D\xB1\xE4\xBA\xAC\xE3\x80\x82\xE6\x97\xA5\xE6\x9C\xAC") == 0);
    free(out);

    out = calloc(1, 1); outn = 0;
    lp_program_append_out(&out, &outn, "Paris", 0, 1);
    lp_program_append_out(&out, &outn, "\xC3\x9C""ber", 0, 1); /* Über */
    assert(strcmp(out, "Paris. \xC3\x9C""ber") == 0);
    free(out);

    out = calloc(1, 1); outn = 0;
    lp_program_append_out(&out, &outn, "\xD0\x9C\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0", 0, 1); /* Москва */
    lp_program_append_out(&out, &outn, "\xD0\xA0\xD0\xBE\xD1\x81\xD1\x81\xD0\xB8\xD1\x8F", 0, 1); /* Россия */
    assert(strcmp(out, "\xD0\x9C\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0. \xD0\xA0\xD0\xBE\xD1\x81\xD1\x81\xD0\xB8\xD1\x8F") == 0);
    free(out);

    /* 3. Full Unicode case-folded & punctuation-trimmed echo detection (accented Latin, Cyrillic, CJK) */
    const char *p_de = "\xC3\x9C""ber?"; /* Über? */
    assert(lp_program_is_prompt_echo((const uint8_t *)p_de, strlen(p_de), "\xC3\xBC""ber", 5, 0) == 1);
    const char *p_ru = "\xD0\x9C\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0!"; /* Москва! */
    const char *t_ru = "\xD0\xBC\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0";  /* москва */
    assert(lp_program_is_prompt_echo((const uint8_t *)p_ru, strlen(p_ru), t_ru, strlen(t_ru), 0) == 1);
    const char *p_ja = "\xE6\x9D\xB1\xE4\xBA\xAC\xEF\xBC\x9F"; /* 東京？ */
    const char *t_ja = "\xE6\x9D\xB1\xE4\xBA\xAC";             /* 東京 */
    assert(lp_program_is_prompt_echo((const uint8_t *)p_ja, strlen(p_ja), t_ja, strlen(t_ja), 0) == 1);
    assert(lp_program_is_prompt_echo((const uint8_t *)"scatter", 7, "cat", 3, 0) == 0);

    /* 4. Multi-anchor combine_clauses must NOT prematurely stop at enough=0.5 while a salient anchor remains open */
    assert(lp_program_should_stop_enough(0, 1, 1000, 2000, 0.5, 1) == 0);
    assert(lp_program_should_stop_enough(0, 1, 1000, 2000, 0.5, 0) == 1);
    assert(lp_program_should_stop_enough(0, 0, 1000, 2000, 0.5, 1) == 1);
    assert(lp_program_should_stop_enough(1, 1, 0, 2000, 0.5, 0) == 0);
    assert(!lp_program_should_stop_enough(0, 1, 53, 105, 0.5, 0));
    assert(!lp_program_should_stop_enough(0, 1, 0.0001, 1, 0.0, 0));
    assert(lp_program_should_stop_enough(0, 1, 0.25, 1, 0.25, 0));
    assert(lp_program_should_stop_enough(0, 1, 0, 0, 0, 0));

    /* 5. Multi-clause structured claim realization preserves [via, rel, target] without wrapping full sentences */
    char lengthy[1501], altered[1501], joined[sizeof lengthy+sizeof altered+32];
    memset(lengthy,'a',1500); lengthy[1500]=0;
    memcpy(altered,lengthy,sizeof lengthy); altered[1450]='b';
    assert(lp_program_is_prompt_echo((const uint8_t *)lengthy,1500,lengthy,1500,0));
    assert(!lp_program_is_prompt_echo((const uint8_t *)lengthy,1500,altered,1500,0));
    assert(lp_program_format_claim_clause(lengthy,"rel",altered,joined,sizeof joined));
    assert(strlen(joined)==3000+strlen(" (rel): "));
    char cbuf[256] = "";
    assert(lp_program_format_claim_clause("France", "capital", "Paris", cbuf, sizeof cbuf) == 1);
    assert(strcmp(cbuf, "France (capital): Paris") == 0);
    assert(lp_program_format_claim_clause("France", "definition", "A country in Europe.", cbuf, sizeof cbuf) == 0);
    assert(lp_program_format_claim_clause("France", "capital", "Paris is in France", cbuf, sizeof cbuf) == 0);

    /* 6. Firmware lateral, transfer, and kinship directives parsed from program.firmware (no C hardcoding override) */
    {
        Firmware pfw = { 0 }; char perr[512] = "";
        assert(firmware_load_checked("program", FW_PULL, &pfw, perr, sizeof perr) == 0 && perr[0] == 0);
        assert(pfw.nlateral_relation >= 10);
        assert(pfw.npolar==2 && pfw.nchess_concepts==7 && pfw.ngenitive==3);
        assert(!firmware_ids_checked(&pfw,perr,sizeof perr));
        assert((pfw.npolar_evidence==3 || pfw.npolar_evidence==4) && pfw.npolar_terminals>1);
        assert(!lp_id_eq(&pfw.comparative_feature_id, &(lp_id){{0}}));
        if (pfw.npolar_evidence==4) assert(!lp_id_eq(&pfw.superlative_feature_id, &(lp_id){{0}}));
        for (int i=0;i<pfw.npolar_terminals;i++){
            lp_id mark=text_ref(CTX[0],(const uint8_t *)pfw.polar_terminals[i],strlen(pfw.polar_terminals[i])).id;
            assert(lp_id_eq(&mark,pfw.polar_terminal_id+i));
        }
        assert(pfw.nkinship_gender==3 && !lp_id_eq(&pfw.kinship_gender_id[0],&pfw.kinship_gender_id[1]));
        lp_id feat[2],gen;
        for (int i=0;i<2;i++) feat[i]=text_ref(CTX[0],(const uint8_t *)pfw.genitive[i],strlen(pfw.genitive[i])).id;
        lp_id_compose(feat,2,&gen);
        assert(lp_id_eq(&pfw.genitive_feature_id,&gen));
        lp_id dep=text_ref(CTX[0],(const uint8_t *)pfw.genitive[2],strlen(pfw.genitive[2])).id;
        assert(lp_id_eq(&dep,&pfw.genitive_relation_id));
        assert(!lp_id_eq(&pfw.polar_id[0], &pfw.polar_id[1]));
        for (int i=0;i<2;i++){
            lp_id expected=text_ref(CTX[0],(const uint8_t *)pfw.polar[i],strlen(pfw.polar[i])).id;
            assert(lp_id_eq(&expected,&pfw.polar_id[i]));
        }
        assert(pfw.ntransfer_acquire >= 8 && pfw.ntransfer_release >= 10);
        assert(pfw.nkinship >= 30 && pfw.npossessive_feature == 2);
    }
    printf("[PASS] Unicode realization and echo, clause formatting, stopping rule and lateral firmware parsing\n");
}

void test_standardization_offline(void){
    /* 1. Generic LpTrajField state table + unified Fréchet/DTW curve scoring */
    LpTrajField *tf = lp_traj_field_new();
    assert(tf != NULL);
    lp_vertex vx[3];
    memset(vx, 0, sizeof vx);
    lp_id_codepoint('a', &vx[0].id);
    lp_id_codepoint('b', &vx[1].id);
    lp_id_codepoint('c', &vx[2].id);
    lp_traj_field_add_curve(tf, vx, 3, 0, 120.0, 2.0, 5, 0.0, 0);
    assert(tf->ncurves == 1);
    double sv = 0.0, sw = 0.0;
    assert(lp_traj_field_lookup_state(tf, &vx[1].id, &sv, &sw) == 1);
    assert(fabs(sv - 120.0) < 1e-9 && sw > 1.0);
    /* Populate real tier0 coordinates on the curve and score identical prefix */
    for (int i = 0; i < 3; i++) {
        lp_ref ar = lp_ref_atom(T0, (uint32_t)('a' + i));
        lp_coord_xyzm(&ar.c, tf->curves[0].pts + (size_t)i * 4u);
    }
    tf->curves[0].plen = 3;
    double qval = 0.0, qw = 0.0;
    assert(lp_traj_field_score_curve(tf, tf->curves[0].pts, 2, 1, &qval, &qw) == 1);
    assert(fabs(qval - 120.0) < 1e-6 && qw > 0.0);
    lp_traj_field_free(tf);

    /* 2. Causal lineage collapsing in witness_attribution_bp */
    lp_id claim = { { 1 } }, w1 = { { 2 } }, w2 = { { 3 } }, shared_lin = { { 9 } };
    Attested att[2] = {
        { .claim = claim, .trunk = w1, .lineage = shared_lin, .games = 4.0, .tokens = 4.0, .score = 4.0, .trust = 0.9, .witness = 1, .has_lineage = 1 },
        { .claim = claim, .trunk = w2, .lineage = shared_lin, .games = 4.0, .tokens = 4.0, .score = 4.0, .trust = 0.8, .witness = 1, .has_lineage = 1 }
    };
    LpWitnessShare shares[8];
    int nw = witness_attribution_bp(att, 2, NULL, 0, 0, shares, 8);
    assert(nw == 1 && lp_id_eq(&shares[0].witness, &shared_lin) && shares[0].share_bp == 10000);
    double folded_info = shares[0].fisher_info;
    nw = witness_attribution_bp(att, 2, &w2, 1, 1, shares, 8);
    assert(nw == 1 && lp_id_eq(&shares[0].witness, &w2) && shares[0].share_bp == 10000);
    assert(shares[0].trust == att[1].trust && shares[0].games == 4);
    lp_id both[] = {w2,w1};
    nw = witness_attribution_bp(att, 2, both, 2, 1, shares, 8);
    assert(nw == 2 && shares[0].share_bp == 5000 && shares[1].share_bp == 5000);
    assert(shares[0].fisher_info + shares[1].fisher_info == folded_info);

    /* 3. Firmware include directive + cycle rejection */
    const char *base_f = "lp_test_inc_base.firmware";
    const char *child_f = "lp_test_inc_child.firmware";
    const char *cyc_f = "lp_test_inc_cycle.firmware";
    FILE *f = fopen(base_f, "wb"); assert(f);
    fputs("k 2.5\nfor pull\nrounds 4\n", f);
    fclose(f);
    f = fopen(child_f, "wb"); assert(f);
    fputs("include lp_test_inc_base.firmware\nfor pull\nbreadth 32\n", f);
    fclose(f);
    f = fopen(cyc_f, "wb"); assert(f);
    fputs("include lp_test_inc_cycle.firmware\n", f);
    fclose(f);

    Firmware *fw=lp_zalloc(sizeof *fw);
    char ferr[256] = "";
    assert(firmware_load_checked(child_f, FW_PULL, fw, ferr, sizeof ferr) == 0);
    assert(fabs(fw->k - 2.5) < 1e-9 && fw->rounds == 4 && fw->breadth == 32);
    assert(firmware_load_checked(cyc_f, FW_PULL, fw, ferr, sizeof ferr) != 0);
    /* Include scope is stack-local. A long comment remains one record,
     * even when a valid directive starts at the old buffer boundary. */
    char name[64];
    for (int i=0;i<=12;i++) {
        snprintf(name,sizeof name,"lp_test_nested_%d.firmware",i);
        f=fopen(name,"wb"); assert(f);
        if (i<12) fprintf(f,"include lp_test_nested_%d.firmware\n",i+1);
        else {
            fputs("hops 27\n#",f);
            for (int j=1;j<1023;j++) fputc(' ',f);
            fputs("hops 1\nfor search\n",f);
        }
        fclose(f);
    }
    f=fopen(child_f,"wb"); assert(f);
    fputs("for pull\ninclude lp_test_nested_0.firmware\ninclude lp_test_nested_0.firmware\nbreadth 41\n",f);
    fclose(f);
    assert(firmware_load_checked(child_f,FW_PULL,fw,ferr,sizeof ferr)==0);
    assert(fw->hops==27 && fw->breadth==41);
    /* The cache and receipt must both change on an equal-length edit
     * inside a repeated transitive include, regardless of filesystem time. */
    lp_id old_image=fw->id.image_id;
    assert(firmware_source_image(fw,NULL,NULL,ferr,sizeof ferr)==0);
    f=fopen("lp_test_nested_12.firmware","r+b"); assert(f);
    fputs("hops 28",f);
    fclose(f);
    assert(firmware_source_image(fw,NULL,NULL,ferr,sizeof ferr)!=0);
    assert(firmware_load_checked(child_f,FW_PULL,fw,ferr,sizeof ferr)==0);
    assert(fw->hops==28 && !lp_id_eq(&old_image,&fw->id.image_id));
    for (int i=0;i<=12;i++) {
        snprintf(name,sizeof name,"lp_test_nested_%d.firmware",i);
        remove(name);
    }
    const char *invalid[]={"breadth 1.5","nearest 1e100","rounds 1.01","steps -0.1",
        "walks 4.2","walkfan 2147483648","hops 1e-9999","take chain 1 x |",
        "take chain 1 x | | y","property ili","property ili value:",
        "property ili axis:1:upos","property missing_list x","property ili \"unterminated",
        "lexicalization a b c d e","role nan a",
        "role_frame a b c d e",
        "frames p l s a al pt iv ax ap dt vc ps oa cs ag tr po sf\nrole_frame a b c d",
        "frames p l s a al pt iv ax ap dt vc ps oa cs ag tr po sf\nrole_frame a b c d e f"};
    for (size_t i=0;i<sizeof invalid/sizeof *invalid;i++) {
        f=fopen(child_f,"wb"); assert(f);
        fprintf(f,"for pull\n%s\n",invalid[i]);
        fclose(f);
        assert(firmware_load_checked(child_f,FW_PULL,fw,ferr,sizeof ferr)!=0);
    }
    f=fopen(child_f,"wb"); assert(f);
    fputs("for pull\ntake chain 1",f);
    for (int i=0;i<=FW_CHAIN;i++) fputs(" x",f);
    fclose(f);
    assert(firmware_load_checked(child_f,FW_PULL,fw,ferr,sizeof ferr)!=0);
    f=fopen(child_f,"wb"); assert(f);
    fputs("for pull\nrole by ",f);
    for (size_t i=0;i<sizeof fw->role_by;i++) fputc('z',f);
    fclose(f);
    assert(firmware_load_checked(child_f,FW_PULL,fw,ferr,sizeof ferr)!=0);
    lp_free(fw);
    remove(base_f); remove(child_f); remove(cyc_f);

    /* 4. Formal proof-state search fail-closed contract & JSON serialization offline */
    LpProofResult pr = { 0 };
    assert(lp_proof_search(NULL, "", NULL, 0, 0, 4, &pr) == 2 && pr.abstained == 1);
    assert(lp_proof_search((PGconn *)1, "riemannZeta", NULL, 0, 1, 4, &pr) == 0 &&
           pr.abstained == 1 && pr.db_probes == 0 && strcmp(pr.source, "abstained") == 0);
    lp_buf pj = { 0 };
    lp_proof_result_json(&pr, &pj);
    lp_buf_byte(&pj, 0);
    assert(strstr((const char *)pj.b, "\"abstained\":true") != NULL);
    assert(strstr((const char *)pj.b, "\"source\":\"abstained\"") != NULL);
    lp_buf_free(&pj);

    /* 5. Multi-witness path templates ({dir}, {name}, {prefix _}) & per-group witness trunks */
    {
        Source s = {0};
        snprintf(s.name, sizeof s.name, "test-ud");
        snprintf(s.witness, sizeof s.witness, "{dir}");
        snprintf(s.called, sizeof s.called, "Test UD treebanks");
        snprintf(s.witness_lang, sizeof s.witness_lang, "{prefix _}");
        assert(source_has_witness_template(&s) == 1);
        assert(strcmp(source_called(&s), "Test UD treebanks") == 0);

        char out[256];
        source_named_for("{dir}", "/data/UD/UD_English-EWT/en_ewt-ud-train.conllu", out, sizeof out);
        assert(strcmp(out, "UD_English-EWT") == 0);
        source_named_for("{dir}", "E:\\Data\\UD\\UD_Dutch-Alpino\\nl_alpino-ud-test.conllu", out, sizeof out);
        assert(strcmp(out, "UD_Dutch-Alpino") == 0);
        source_named_for("{prefix _}", "/data/UD/UD_English-EWT/en_ewt-ud-train.conllu", out, sizeof out);
        assert(strcmp(out, "en") == 0);
        source_named_for("{prefix _}", "/data/UD/UD_Dutch-Alpino/nl_alpino-ud-test.conllu", out, sizeof out);
        assert(strcmp(out, "nl") == 0);
        source_named_for("{name}", "/data/UD/UD_English-EWT/en_ewt-ud-train.conllu", out, sizeof out);
        assert(strcmp(out, "en_ewt-ud-train") == 0);

        table_init(); ctx_open(1); table_size(1u << 20);
        File fs[2] = {0};
        fs[0].path = "/data/UD/UD_English-EWT/en_ewt-ud-train.conllu";
        fs[0].source = &s; fs[0].has_file = 1;
        fs[0].file = text_ref(CTX[0], (const uint8_t *)"english file", 12);
        fs[1].path = "/data/UD/UD_Dutch-Alpino/nl_alpino-ud-test.conllu";
        fs[1].source = &s; fs[1].has_file = 1;
        fs[1].file = text_ref(CTX[0], (const uint8_t *)"dutch file", 10);

        SourceGroup *groups = NULL; size_t ng = 0; Ref parent = {0};
        assert(source_group_trunks(&s, fs, 2, &groups, &ng, &parent) == 1);
        assert(ng == 2);
        assert(strcmp(groups[0].name, "UD_Dutch-Alpino") == 0);
        assert(strcmp(groups[1].name, "UD_English-EWT") == 0);
        assert(!lp_id_eq(&groups[0].trunk.id, &groups[1].trunk.id));
        assert(!lp_id_eq(&parent.id, &groups[0].trunk.id) && !lp_id_eq(&parent.id, &groups[1].trunk.id));
        assert(groups[0].has_lang == 1 && groups[1].has_lang == 1);
        assert(!lp_id_eq(&groups[0].lang_claim.id, &groups[1].lang_claim.id));
        free(groups);

        /* Mixed language prefixes in the same witness group must fail loud */
        File bad[2] = { fs[0], fs[0] };
        bad[1].path = "/data/UD/UD_English-EWT/nl_wrong-ud-test.conllu";
        groups = NULL; ng = 0;
        assert(source_group_trunks(&s, bad, 2, &groups, &ng, &parent) < 0);
        table_reset();
    }
    /* 6. 4D geometry operators (shape sub/hausdorff firmware, Karcher mean, sub-trajectory Frechet vs Hausdorff) */
    {
        const char *shape_f = "lp_test_shape_geom.firmware";
        FILE *sf = fopen(shape_f, "wb"); assert(sf);
        fputs("for pull\nshape sub\n", sf); fclose(sf);
        Firmware *sfw=lp_zalloc(sizeof *sfw); char serr[256] = "";
        assert(firmware_load_checked(shape_f, FW_PULL, sfw, serr, sizeof serr) == 0 && sfw->shape == FW_FRECHET_SUB);
        sf = fopen(shape_f, "wb"); assert(sf);
        fputs("for pull\nshape hausdorff\n", sf); fclose(sf);
        memset(sfw, 0, sizeof *sfw);
        assert(firmware_load_checked(shape_f, FW_PULL, sfw, serr, sizeof serr) == 0 && sfw->shape == FW_HAUSDORFF);
        lp_free(sfw);
        remove(shape_f);

        const double pts[12] = {
            1.0, 0.0, 0.0, 0.0,
            0.0, 1.0, 0.0, 0.0,
            0.0, 0.0, 1.0, 0.0
        };
        const double rev[12] = {
            0.0, 0.0, 1.0, 0.0,
            0.0, 1.0, 0.0, 0.0,
            1.0, 0.0, 0.0, 0.0
        };
        const double longer[20] = {
            0.0, 0.0, 0.0, 1.0,
            1.0, 0.0, 0.0, 0.0,
            0.0, 1.0, 0.0, 0.0,
            0.0, 0.0, 1.0, 0.0,
            0.0, 0.0, 0.0, -1.0
        };
        double kmean[4] = {0};
        assert(lp_karcher_mean4(pts, 3, kmean));
        assert(fabs(kmean[0] - kmean[1]) < 1e-9 && fabs(kmean[1] - kmean[2]) < 1e-9 && fabs(kmean[3]) < 1e-9);
        size_t ms = 0, me = 0;
        assert(lp_frechet4_sub(pts, 3, longer, 5, &ms, &me) < 1e-12 && ms == 1 && me == 3);
        assert(lp_hausdorff4(pts, 3, rev, 3) < 1e-12 && lp_frechet4(pts, 3, rev, 3) > 1.0);
    }
    /* 7. Plane 3 (tier0.bin 4D S^3 codepoint-curve Frechet) + Plane 4 (UCD Case_Folding/NFD) form bridge */
    {
        static const struct { const char *a; const char *b; int expect; } FORM_CASES[] = {
            { "CapableOf",      "capable of",      1 },
            { "UsedFor",        "used for",        1 },
            { "MadeOf",         "made of",         1 },
            { "PartOf",         "part of",         1 },
            { "NotCapableOf",   "not capable of",  1 },
            { "AtLocation",     "at location",     1 },
            { "HasProperty",    "has property",    1 },
            { "Capital",        "capital",         1 },
            { "\xC3\x84pfel",   "Apfel",           1 }, /* UTF-8 Äpfel vs Apfel */
            { "caf\xC3\xA9",    "cafe",            1 }, /* UTF-8 café vs cafe */
            /* S^3 minimal-pair negative controls: close on S^3 but rejected by Plane 4 UCD */
            { "part",           "park",            0 },
            { "dog",            "cat",             0 },
            { "king",           "ring",            0 },
            { "jx",             "kx",              0 },
            { "CapableOf",      "made of",         0 },
            { "UsedFor",        "part of",         0 },
            { "capable",        "incapable",       0 },
        };
        for (size_t fi = 0; fi < sizeof FORM_CASES / sizeof FORM_CASES[0]; fi++) {
            double d = INFINITY;
            int got = lp_program_codepoint_frechet_eq(
                (const uint8_t *)FORM_CASES[fi].a, strlen(FORM_CASES[fi].a),
                (const uint8_t *)FORM_CASES[fi].b, strlen(FORM_CASES[fi].b), &d);
            assert(got == FORM_CASES[fi].expect);
            if (FORM_CASES[fi].expect) assert(d >= 0.0 && d <= 0.30);
        }
    }
    /* 8. Positive presence-proof cache isolation across database incarnations (Laplace-Engine#199) */
    {
        DbReadCache *rc = db_cache_new(1u << 20);
        assert(rc);
        lp_id db_a = {0}, db_b = {0}, ent = {0};
        assert(lp_blake3_128((const uint8_t *)"[1,1,100,200,10,300,11,400,400]", 31, &db_a));
        assert(lp_blake3_128((const uint8_t *)"[1,1,101,200,10,300,11,400,400]", 31, &db_b));
        assert(lp_blake3_128((const uint8_t *)"closure-participant", 19, &ent));
        assert(!db_known_path(rc, &db_a, 0, &ent, 1));
        db_remember_path(rc, &db_a, 0, &ent, 1);
        /* Same database identity, epoch, and tier -> valid reuse */
        assert(db_known_path(rc, &db_a, 0, &ent, 1));
        /* Replaced database at same epoch 0 -> must NOT reuse proof */
        assert(!db_known_path(rc, &db_b, 0, &ent, 1));
        /* Same database after deletion epoch bump -> must NOT reuse proof */
        assert(!db_known_path(rc, &db_a, 1, &ent, 1));
        /* Different tier on same database -> must NOT reuse proof */
        assert(!db_known_path(rc, &db_a, 0, &ent, 2));
        /* Missing database identity -> fail-closed */
        assert(!db_known_path(rc, NULL, 0, &ent, 1));
        db_remember_path(rc, NULL, 0, &ent, 1);
        assert(!db_known_path(rc, NULL, 0, &ent, 1));
        db_cache_free(rc);
    }
    /* 9. Firmware role_predicate_class parsing & clause-initial interrogative head rules (#188) */
    {
        const char *rpc_bad = "lp_test_rpc_bad.firmware";
        FILE *bf = fopen(rpc_bad, "wb"); assert(bf);
        fputs("for pull\nrole_predicate_class Time P31 Q18636219\n", bf); fclose(bf);
        Firmware *fw_tmp = lp_zalloc(sizeof *fw_tmp); char ferr[256] = "";
        /* Must fail if declared before role_frame */
        assert(firmware_load_checked(rpc_bad, FW_PULL, fw_tmp, ferr, sizeof ferr) != 0);
        bf = fopen(rpc_bad, "wb"); assert(bf);
        fputs("for pull\nframes p l s as aa pi i a ap d v pa oa c ar t po sf\n"
              "role_frame \"consist of\" Inheritance \"thematic role\" Time Temporal_collocation\n"
              "role_predicate_class Time P31\n", bf); fclose(bf);
        memset(fw_tmp, 0, sizeof *fw_tmp);
        /* Must fail if arity != 3 */
        assert(firmware_load_checked(rpc_bad, FW_PULL, fw_tmp, ferr, sizeof ferr) != 0);
        bf = fopen(rpc_bad, "wb"); assert(bf);
        fputs("for pull\nframes p l s as aa pi i a ap d v pa oa c ar t po sf\n"
              "role_frame \"consist of\" Inheritance \"thematic role\" Time Temporal_collocation Location Locative_relation\n"
              "role_predicate_class Time \"Wikidata datatype\" time\n"
              "role_predicate_class Location P31 Q18635217\n", bf); fclose(bf);
        memset(fw_tmp, 0, sizeof *fw_tmp);
        assert(firmware_load_checked(rpc_bad, FW_PULL, fw_tmp, ferr, sizeof ferr) == 0);
        assert(fw_tmp->nrole_pred_class == 6);
        assert(strcmp(fw_tmp->role_pred_class[0], "Time") == 0);
        assert(strcmp(fw_tmp->role_pred_class[1], "Wikidata datatype") == 0);
        assert(strcmp(fw_tmp->role_pred_class[2], "time") == 0);
        assert(strcmp(fw_tmp->role_pred_class[3], "Location") == 0);
        assert(strcmp(fw_tmp->role_pred_class[4], "P31") == 0);
        assert(strcmp(fw_tmp->role_pred_class[5], "Q18635217") == 0);
        lp_free(fw_tmp);
        remove(rpc_bad);

        /* Clause-initial interrogative head vs metalinguistic mention after VERB */
        const lp_highway *hw = lp_highway_map(NULL);
        const lp_bank *upos = hw ? lp_highway_bank(hw, "upos") : NULL;
        assert(upos && upos->list);
        lp_id verb_id = lp_highway_at(hw, upos->list, LP_UPOS_SLOT_VERB)->id;
        lp_id adv_id  = lp_highway_at(hw, upos->list, LP_UPOS_SLOT_ADV)->id;
        lp_id cconj_id = lp_highway_at(hw, upos->list, LP_UPOS_SLOT_CCONJ)->id;
        int comp[4] = {1, 1, 1, 1};
        uint32_t sent[4] = {0, 0, 0, 0};
        uint8_t is_int[4] = {1, 0, 0, 1};
        lp_id rread[4] = { adv_id, verb_id, cconj_id, adv_id };
        State st_t = {0};
        st_t.nocc = 4; st_t.composed = comp; st_t.sentence = sent;
        st_t.occ_interrogative = is_int; st_t.role_read = rread;
        /* Index 0 (sentence-initial ADV PronType=Int) and index 3 (after CCONJ) are heads */
        assert(lp_occ_is_interrogative_head(&st_t, 0) == 1);
        assert(lp_occ_is_interrogative_head(&st_t, 3) == 1);
        /* Index 3 preceded by VERB ("Define where") is NOT an interrogative head */
        rread[2] = verb_id;
        assert(lp_occ_is_interrogative_head(&st_t, 3) == 0);
    }
    puts("[PASS] Standardization offline suite (LpTrajField, 4D Karcher/Frechet-sub/Hausdorff, S^3 Frechet+UCD form bridge, proof_search fail-closed, lineage attribution, firmware include/cycle, multi-witness groups, presence db_identity isolation)");
}

/* Caller supplies a multilingual word, two independently verified
 * languages and one absent language. One ranked sense cannot establish
 * both memberships. An empty authorization scope must establish neither. */
/* Compare the packed last-meeting filter with the election's original
 * logical-position rule on the actual postings, including repeated keys. */
