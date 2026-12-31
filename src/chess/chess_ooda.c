/* Conversational chess is a computed projection of this turn. The same
 * session, witness and role boundaries apply as for every other response. */
#include "chess_ooda.h"
#include "chess_search.h"
#include "chess_tablebase.h"
#include "forward/program_endpoints.h"
#include "laplace/os.h"

/* Read only the canonical position field on an assistant's Ring-1 path.
 * Cold messages have scalar handles. Inline history supplies UAX spans.
 * The independently composed position ID must agree with the FEN. */
static int append_field(const FrameWord *w,char *dst,size_t *used,size_t cap){
    if (w->bytes){
        if (w->len>=cap-*used) return 0;
        memcpy(dst+*used,w->bytes,w->len);
        *used+=w->len;
        return 1;
    }
    size_t count=w->nscalars ? w->nscalars : 1;
    for (size_t i=0;i<count;i++){
        int64_t cp=lp_tier0_codepoint(T0,w->nscalars ? w->scalars+i : &w->id);
        if (cp<=0 || cp>=128 || *used+1>=cap) return 0;
        dst[(*used)++]=(char)cp;
    }
    return 1;
}

int lp_chess_history_board(lp_text *text,const FrameInput *history,Bd *board){
    if (!history || !history->words.n) return 0;
    lp_id marker,bar;
    lp_text_id(text,"FEN",3,&marker);
    lp_id_codepoint('|',&bar);
    for (size_t i=history->words.n;i--;){
        const FrameWord *w=history->words.v+i;
        if (!w->assistant || lp_pf_word_ring(w)!=LP_RING_USER || !eq(w->id,marker)) continue;
        char field[LP_CHESS_FEN+48];
        size_t used=0;
        int bars=0;
        for (size_t j=i+1;j<history->words.n;j++){
            const FrameWord *next=history->words.v+j;
            if (next->message!=w->message || !next->assistant || lp_pf_word_ring(next)!=LP_RING_USER) break;
            if (eq(next->id,bar) && ++bars==2) break;
            if (!append_field(next,field,&used,sizeof field)) break;
        }
        field[used]=0;
        if (bars!=2 || strncmp(field,": ",2)) continue;
        char *sep=strstr(field," | ");
        if (!sep || strlen(sep+3)!=33 || sep[35]!=' ') continue;
        *sep=0;
        Bd b;
        char canonical[LP_CHESS_FEN],hex[33];
        if (!lp_chess_board_fen(&b,field+2,strlen(field+2),0) ||
            king_sq(&b,0)<0 || king_sq(&b,1)<0) return -1;
        lp_chess_fen_of(&b,canonical);
        lp_id id; lp_chess_id_position(&b,&id); lp_id_hex(&id,hex);
        if (strcmp(canonical,field+2) || memcmp(hex,sep+3,32)) return -1;
        *board=b;
        return 1;
    }
    return 0;
}

static int square(const uint8_t *p,size_t n){
    if (n!=2 || p[1]<'1' || p[1]>'8') return -1;
    int file=tolower(p[0])-'a';
    return file<0 || file>=8 ? -1 : (p[1]-'1')*8+file;
}

static int match_uci(const Bd *b,const char *tok,size_t len,const Mv *moves,int count){
    if (len<4 || len>5) return -1;
    char low[8];
    for (size_t i=0;i<len;i++) low[i]=(char)tolower((unsigned char)tok[i]);
    low[len]=0;
    if (square((uint8_t *)low,2)<0 || square((uint8_t *)low+2,2)<0) return -1;
    for (int i=0;i<count;i++){
        char uci[8];
        if (!lp_chess_move_uci(moves+i,b,uci) && !strcmp(uci,low)) return i;
    }
    return -1;
}

static int named(lp_id id,const lp_id *names,int n){
    for (int i=0;i<n;i++) if (eq(id,names[i])) return 1;
    return 0;
}

/* Query words and any attested lemmas together. The lexical claim, not
 * surface similarity or an unqualified co-occurrence, identifies a piece. */
static void piece_readings(State *st,lp_idmap *forms){
    const Firmware *fw=st->fw;
    if (!lp_idmap_count(forms) || !fw->nchess_concepts || st->lexical.np!=3 ||
        !st->pg || !allowed(&(Evidence){.st=st},st->lexical.sense)) return;
    Strands lemmas={0};
    if (fw->nframe>FB_LEMMA){
        Evidence e={.st=st};
        collect(&e,forms,&fw->id.frame[FB_LEMMA],&lemmas);
        for (size_t i=0;i<lemmas.n;i++) lp_idmap_put(forms,&lemmas.v[i].b,NULL);
    }
    EndpointRows claims=read_subject_predicates(st,lp_idmap_keys(forms),(int)lp_idmap_count(forms),
                                                &st->lexical.sense,1);
    Ids paths={0},owners={0};
    for (int i=0;i<claims.n;i++){
        Hold *h=claims.rows+i;
        if (!h->claim || !h->stood || h->r.rating<=LP_GLICKO_RATING ||
            lp_confidence(&h->r,fw->k)<fw->confidence_floor) continue;
        lp_path p=endpoint_path(h);
        if (p.n!=3 || !eq(lp_path_id(p,1),st->lexical.sense)) continue;
        lp_push(&paths,lp_path_id(p,2));
        lp_push(&owners,lp_path_id(p,0));
    }
    release_endpoint_rows(&claims);
    uint64_t before=reader_trips(st->rd);
    if (paths.n) reader_prefetch_direct(st->rd,paths.v,paths.n);
    for (size_t i=0;i<paths.n;i++){
        lp_id tuple[3];
        if (reader_parts(st->rd,paths.v+i,tuple,3)!=3 || !eq(tuple[0],owners.v[i])) continue;
        unsigned *bits=lp_idmap_lookup(forms,tuple);
        if (!bits) continue;
        for (int k=0;k<fw->nchess_concepts;k++)
            if (eq(tuple[st->lexical.concept],fw->chess_concept_id[k])) *bits|=1u<<(k+1);
    }
    uint64_t trips=reader_trips(st->rd)-before;
    st->trips+=trips; st->work.db_probes+=trips;
    for (size_t i=0;i<lemmas.n;i++){
        unsigned *dst=lp_idmap_lookup(forms,&lemmas.v[i].a);
        const unsigned *src=lp_idmap_lookup(forms,&lemmas.v[i].b);
        if (src && dst) *dst|=*src;
    }
    lp_vec_free(&owners); lp_vec_free(&paths); lp_vec_free(&lemmas);
}

/* Standalone SAN or UCI consumes the whole notation. A legal square
 * embedded in unrelated prose is insufficient to route a turn. */
static int notation(const Bd *b,const uint8_t *s,size_t n,const Mv *all,int na){
    while (n && isspace(*s)) { s++; n--; }
    while (n && (isspace(s[n-1]) || s[n-1]=='.' || s[n-1]=='!' || s[n-1]=='?')) n--;
    size_t i=0;
    while (i<n && isdigit(s[i])) i++;
    if (i && i<n && s[i]=='.'){
        while (i<n && (s[i]=='.' || isspace(s[i]))) i++;
        s+=i; n-=i;
    }
    if (!n || n>31 || memchr(s,0,n)) return -1;
    int match=match_uci(b,(const char *)s,n,all,na);
    if (match>=0) return match;
    size_t end=n;
    while (end && (s[end-1]=='+' || s[end-1]=='#')) end--;
    if (end && strchr("NBRQK",s[end-1])) {
        end--;
        if (end && s[end-1]=='=') end--;
    }
    int castle=end>=3 && (s[0]=='O' || s[0]=='0') && s[1]=='-';
    if (!castle && (end<2 || square(s+end-2,2)<0)) return -1;
    return lp_chess_san_match(b,(const char *)s,n,all,na);
}

static int conversational_move(State *st,const Bd *b,const Mv *moves,int n,int force,int ongoing){
    const Firmware *fw=st->fw;
    int direct=notation(b,st->prompt_text,st->prompt_len,moves,n);
    if (direct>=0) return direct;
    int target=-1,source=-1,cue=0,qs=0,ks=0,first_square=-1;
    lp_idmap *forms=lp_idmap_sized(sizeof(unsigned));
    for (int i=0;i<st->nocc;i++){
        int sq=square(st->prompt_text+st->occ_off[i],st->occ_len[i]);
        if (sq>=0){
            if (source>=0){ first_square=-1; break; }
            if (target<0) first_square=i;
            source=target; target=sq;
            continue;
        }
        if (!st->composed[i]) continue;
        lp_id keys[2]={st->occ[i]};
        int nkeys=1+lp_program_case_key(st,i,0,keys+1);
        for (int k=0;k<nkeys;k++){
            if (named(keys[k],fw->chess_context_id,fw->nchess_context)) cue=i+1;
            if (named(keys[k],fw->chess_queenside_id,fw->nchess_queenside)) qs=1;
            if (named(keys[k],fw->chess_kingside_id,fw->nchess_kingside)) ks=1;
            if (target<0) lp_idmap_put(forms,keys+k,NULL);
        }
    }
    int result=force ? -1 : -2;
    if (cue){
        size_t at=st->occ_off[cue-1]+st->occ_len[cue-1];
        int idx=notation(b,st->prompt_text+at,st->prompt_len-at,moves,n);
        if (idx>=0){ result=idx; goto done; }
    }
    if (first_square<0 && !qs && !ks && !force && !ongoing) goto done;
    piece_readings(st,forms);
    unsigned kinds=0;
    for (size_t i=0;i<lp_idmap_count(forms);i++) kinds|=*(unsigned *)lp_idmap_at(forms,i);
    if (first_square>=0 && (kinds & ((1u<<(KING+1))-1u))){
        result=-1;
        for (int i=0;i<n;i++){
            const Mv *m=moves+i;
            if (m->castle || m->drop || m->to!=target || (source>=0 && m->from!=source) ||
                !(kinds & (1u<<abs(b->sq[m->from])))) continue;
            if (result>=0){ result=-1; break; }
            result=i;
        }
    } else if (target<0 && (kinds & (1u<<(KING+1))) && !(qs && ks)){
        const char *san=qs ? "O-O-O" : "O-O";
        result=lp_chess_san_match(b,san,strlen(san),moves,n);
    }
done:
    lp_idmap_free(forms);
    return result;
}

static int fail_chess(LpForwardResult *out,const char *error){
    snprintf(out->error,sizeof out->error,"%s",error);
    out->exit_code=1;
    return 1;
}

int lp_chess_ooda_try_turn(State *st,const LpForwardRequest *req,const FrameInput *history,
                           LpForwardResult *out,FrameProjection *projection){
    const Firmware *fw=st->fw;
    int explicit_fen=req->chess_fen && *req->chess_fen;
    int force=explicit_fen || !strcmp(fw->verifier,"chess");
    if (!force && !fw->nchess_concepts) return 0;

    /* Either notation contains a square or a castling, or a castling
     * command is qualified by an active game or a declared side. */
    int candidate=force;
    for (size_t i=1;i<st->prompt_len && !candidate;i++)
        candidate=square(st->prompt_text+i-1,2)>=0 || st->prompt_text[i]=='-';
    if (!candidate){
        for (int i=0;i<st->nocc && !candidate;i++){
            if (!st->composed[i]) continue;
            lp_id keys[2]={st->occ[i]};
            int nkeys=1+lp_program_case_key(st,i,0,keys+1);
            for (int k=0;k<nkeys && !candidate;k++)
                candidate=named(keys[k],fw->chess_queenside_id,fw->nchess_queenside) ||
                          named(keys[k],fw->chess_kingside_id,fw->nchess_kingside);
        }
    }
    if (!candidate && !history->words.n) return 0;
    Bd b;
    int recovered=0;
    if (explicit_fen){
        if (!lp_chess_board_fen(&b,req->chess_fen,strlen(req->chess_fen),0) ||
            king_sq(&b,0)<0 || king_sq(&b,1)<0)
            return fail_chess(out,"invalid chess position");
    } else {
        recovered=lp_chess_history_board(st->c,history,&b);
        if (recovered<0){
            if (!candidate) return 0;
            return fail_chess(out,"chess session position and identifier disagree");
        }
        if (!recovered && !candidate) return 0;
        if (!recovered) lp_chess_board_start(&b);
    }

    Mv moves[LP_CHESS_MOVES];
    int count=lp_chess_gen(&b,moves);
    int pre_legal=count;
    int idx=conversational_move(st,&b,moves,count,force,recovered);
    if (idx==-2) return 0;
    lp_id before; lp_chess_id_position(&b,&before);
    char before_hex[33],position_hex[33],fen[LP_CHESS_FEN],msg[1536];
    lp_id_hex(&before,before_hex);
    out->ooda_rounds_run=1;
    int length=0;
    if (idx<0){
        lp_chess_fen_of(&b,fen);
        snprintf(out->disposition,sizeof out->disposition,"rejected: illegal_chess_move");
        length=snprintf(msg,sizeof msg,"Illegal or ambiguous chess move from position %s (%d legal moves available).",fen,count);
        if (req->receipt_out) fprintf(req->receipt_out,
            "{\"event\":\"chess\",\"status\":\"rejected\",\"verifier\":\"illegal_move\",\"recovered\":%s,"
            "\"before\":\"%s\",\"legal_moves\":%d,\"termination\":\"illegal_move\"}\n",
            recovered?"true":"false",before_hex,pre_legal);
    } else {
        char user_san[16],user_uci[8];
        lp_chess_san_of(&b,moves+idx,moves,count,1,user_san);
        lp_chess_move_uci(moves+idx,&b,user_uci);
        lp_chess_make(&b,moves+idx);
        int res=lp_chess_result(&b);
        LpChessSearchPolicy pol=lp_chess_search_policy();
        /* Untimed conversational turns must be bounded deterministically by depth/nodes,
         * never cut off by wall-clock drift during root DB probes (AGENTS.md §4 / #185). */
        pol.max_wall_us=0;
        if (req->seed_value>=0) pol.seed=(uint64_t)req->seed_value;
        LpChessSearchResult reply={0};
        if (res==LP_CHESS_ON){
            lp_chess_fen_of(&b,fen);
            int rc=lp_chess_search(st->pg,fen,NULL,st->witness_scope,st->nwitness_scope,st->witness_scoped,&pol,&reply);
            st->trips+=reply.db_probes;
            st->work.db_probes+=reply.db_probes;
            if (rc || !reply.best_uci[0]){
                snprintf(out->disposition,sizeof out->disposition,"failed: chess_search");
                snprintf(out->error,sizeof out->error,"chess search did not produce a verified move (rc=%d)",rc);
                if (req->receipt_out) fprintf(req->receipt_out,
                    "{\"event\":\"chess\",\"status\":\"search_failed\",\"verifier\":\"legal\",\"rc\":%d,"
                    "\"recovered\":%s,\"before\":\"%s\",\"user_uci\":\"%s\",\"legal_moves\":%d,"
                    "\"max_depth\":%d,\"max_nodes\":%llu,\"db_probes\":%llu,\"termination\":\"search_error\"}\n",
                    rc,recovered?"true":"false",before_hex,user_uci,pre_legal,
                    pol.max_depth,(unsigned long long)pol.max_nodes,(unsigned long long)reply.db_probes);
                out->exit_code=1;
                return 1;
            }
            count=lp_chess_gen(&b,moves);
            int ri=match_uci(&b,reply.best_uci,strlen(reply.best_uci),moves,count);
            if (ri<0) return fail_chess(out,"chess search returned an illegal move");
            lp_chess_make(&b,moves+ri);
        }
        lp_id after; lp_chess_id_position(&b,&after);
        lp_id_hex(&after,position_hex);
        lp_chess_fen_of(&b,fen);
        lp_mask256 mask=lp_chess_board_form_mask(&b);
        char desc[512]; lp_chess_form_mask_describe(&mask,desc,sizeof desc);
        if (res!=LP_CHESS_ON){
            static const char *const results[]={"*","1-0","0-1","1/2-1/2"};
            snprintf(out->disposition,sizeof out->disposition,"answered: chess_terminal");
            length=snprintf(msg,sizeof msg,"Played %s (%s). Game over: %s. FEN: %s | %s | form: %s",
                            user_san,user_uci,results[res],fen,position_hex,desc);
            if (req->receipt_out) fprintf(req->receipt_out,
                "{\"event\":\"chess\",\"status\":\"terminal\",\"verifier\":\"legal\",\"recovered\":%s,"
                "\"before\":\"%s\",\"user_uci\":\"%s\",\"reply_uci\":\"\",\"position\":\"%s\","
                "\"result\":\"%s\",\"termination\":\"terminal\"}\n",
                recovered?"true":"false",before_hex,user_uci,position_hex,results[res]);
        } else {
            const char *term = abs(reply.score_cp) >= 199900 ? "mate" :
                               (pol.max_nodes && reply.nodes_searched >= pol.max_nodes) ? "node_limit" :
                               "depth_limit";
            snprintf(out->disposition,sizeof out->disposition,"answered: chess_ooda");
            length=snprintf(msg,sizeof msg,
                "%s (%s) [after %s (%s)] | score %d cp | depth %d | nodes %llu | mode %s | FEN: %s | %s | form: %s",
                reply.best_san[0]?reply.best_san:reply.best_uci,reply.best_uci,user_san,user_uci,
                reply.score_cp,reply.depth_reached,(unsigned long long)reply.nodes_searched,
                reply.source,fen,position_hex,desc);
            if (req->receipt_out) fprintf(req->receipt_out,
                "{\"event\":\"chess\",\"status\":\"reply\",\"verifier\":\"legal\",\"recovered\":%s,"
                "\"before\":\"%s\",\"user_uci\":\"%s\",\"reply_uci\":\"%s\",\"position\":\"%s\","
                "\"source\":\"%s\",\"score_cp\":%d,\"depth\":%d,\"nodes\":%llu,"
                "\"max_depth\":%d,\"max_nodes\":%llu,\"db_probes\":%llu,\"search_wall_us\":%llu,"
                "\"termination\":\"%s\"}\n",
                recovered?"true":"false",before_hex,user_uci,reply.best_uci,position_hex,
                reply.source[0]?reply.source:"search",reply.score_cp,reply.depth_reached,
                (unsigned long long)reply.nodes_searched,pol.max_depth,(unsigned long long)pol.max_nodes,
                (unsigned long long)reply.db_probes,(unsigned long long)reply.wall_us,term);
        }
        out->ooda_verified=1;
    }
    if (length<=0 || (size_t)length>=sizeof msg) return fail_chess(out,"invalid chess response size");
    lp_id response;
    if (!lp_text_id(st->c,msg,(size_t)length,&response)) return fail_chess(out,"invalid chess response");
    *projection=(FrameProjection){.active=1,.ordinal=0,.prior_answer=strdup(msg),.prior_length=(size_t)length,
        .proposal={.id=response,.kind=P_COMPUTED,.occ=-1,.shape=INFINITY,.conf=1,.force=1}};
    bit_union(st->pool,&projection->proposal.by[CH_STRAND],&st->open);
    return 1;
}
