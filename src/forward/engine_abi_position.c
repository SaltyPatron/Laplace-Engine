/* A position audit preserves every legal successor. Explore elects a sized
 * page from the same successors with positive game-altitude evidence. */
#include "engine_abi_reads.h"
#include "chess/chess_search.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(LpEnginePositionQuery)==40 && sizeof(LpEngineContinuation)==104 &&
    offsetof(LpEngineContinuation,games)==72 && sizeof(LpEnginePosition)==96 &&
    offsetof(LpEnginePosition,moves)==64,"position ABI");

typedef struct {
    const LpEnginePositionQuery *q;
    LpEnginePosition *result;
    int audit;
    LpEngineCancelled cancelled;
    void *context;
} PositionRead;

static int compare_moves(const void *a,const void *b){
    const LpEngineContinuation *x=a,*y=b;
    if(x->games!=y->games)return x->games>y->games?-1:1;
    if(x->confidence!=y->confidence)return x->confidence>y->confidence?-1:1;
    return memcmp(x->claim.b,y->claim.b,sizeof x->claim.b);
}

static int inspect_position(PGconn *pg,void *request,char *error,size_t capacity){
    PositionRead *read=request;
    const LpEnginePositionQuery *q=read->q;
    LpEnginePosition *out=read->result;
    const LpChessLaw *law=lp_chess_law_named(q->variant,q->variant?strlen(q->variant):0);
    Bd board;
    if(!law || !lp_chess_board_law_fen(&board,q->fen,strlen(q->fen),law)){
        snprintf(error,capacity,"Invalid chess law or FEN");return -1;
    }
    for(int i=0;i<q->nuci_moves;i++){
        if(read->cancelled && read->cancelled(read->context))return -1;
        if(!lp_chess_apply_uci(&board,q->uci_moves[i])){
            snprintf(error,capacity,"Illegal UCI move at ply %d",i+1);return -1;
        }
    }
    out->tagged=!lp_chess_is_standard_law(law);
    if(out->tagged && !lp_chess_variant_tag_id(law,&out->variant)){
        snprintf(error,capacity,"Missing chess variant identity");return -1;
    }
    const lp_id *tag=out->tagged?&out->variant:NULL;
    out->side=board.side;
    lp_chess_id_position(&board,&out->position);
    out->form=lp_chess_board_form_mask(&board);
    out->outcome=lp_chess_result(&board);
    if(out->outcome!=LP_CHESS_ON)return 1;
    Mv moves[LP_CHESS_MOVES];
    lp_id next[LP_CHESS_MOVES];
    int n=out->legal=lp_chess_gen(&board,moves);
    if(!n)return 1;
    out->moves=calloc((size_t)n,sizeof *out->moves);
    if(!out->moves){snprintf(error,capacity,"Cannot allocate legal successors");return -1;}
    for(int i=0;i<n;i++){
        LpEngineContinuation *v=out->moves+i;
        Bd child=board;
        lp_chess_make(&child,moves+i);
        lp_chess_id_position(&child,&next[i]);v->next=next[i];
        lp_chess_id_move(&board,moves+i,&v->move);
        lp_chess_transition_id(tag,&out->position,&v->next,&v->claim);
        if(lp_chess_move_uci(moves+i,&board,v->uci)){
            snprintf(error,capacity,"Cannot encode legal UCI move");return -1;
        }
        lp_chess_san_of(&board,moves+i,moves,n,1,v->san);
    }
    int32_t cap,fan;
    if(!lp_chess_trajectory_limits(&cap,&fan)){
        snprintf(error,capacity,"Missing chess trajectory limits");return -1;
    }
    PGresult *rows=lp_chess_continuation_rows(pg,&out->position,next,n,tag,cap,0,error,capacity);
    if(!rows){if(!*error)snprintf(error,capacity,"Cannot read chess continuations");return -1;}
    for(int i=0;i<PQntuples(rows);i++){
        int ordinal=col_i32(rows,i,0);
        if(ordinal<1 || ordinal>n || PQgetlength(rows,i,1)!=sizeof(lp_id) ||
           !lp_id_eq(&next[ordinal-1],col_id(rows,i,1))){
            snprintf(error,capacity,"Mismatched trajectory ordinal");break;
        }
        LpEngineContinuation *v=out->moves+ordinal-1;
        if(v->games || col_i64(rows,i,2)<=0){snprintf(error,capacity,"Invalid trajectory count");break;}
        v->games=col_i64(rows,i,2);
        double white=col_f64(rows,i,3);
        v->rating=board.side?2*LP_GLICKO_RATING-white:white;
        v->deviation=col_f64(rows,i,4);
        lp_rating score={v->rating,v->deviation,0};
        v->confidence=lp_confidence(&score,q->deviation_multiplier);
        out->supported++;
    }
    PQclear(rows);
    if(*error)return -1;
    out->count=n;
    if(!read->audit){
        lp_sort(out->moves,(size_t)n,sizeof *out->moves,compare_moves);
        out->count=q->limit<out->supported?q->limit:out->supported;
    }
    return 1;
}

void lp_engine_positions_free(LpEnginePosition *rows,int32_t count){
    for(int i=0;rows && i<count;i++)free(rows[i].moves);
    free(rows);
}

static int32_t positions(LpEngineHandle *h,const LpEnginePositionQuery *q,const char *snapshot,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancel,void *ctx,
    LpEnginePosition **out,int32_t *count,char *err,size_t cap,int audit){
    if(!out || !count || !err || cap<2)return 2;
    *out=NULL;*count=0;*err=0;
    if(!q || !q->fen || !*q->fen || q->nuci_moves<0 || (q->nuci_moves && !q->uci_moves) ||
       (audit?q->limit!=0:q->limit<1) || !isfinite(q->deviation_multiplier) || q->deviation_multiplier<0){
        snprintf(err,cap,"Invalid chess read parameters");return 2;
    }
    PositionRead read={q,calloc(1,sizeof(LpEnginePosition)),audit,cancel,ctx};
    if(!read.result){snprintf(err,cap,"Cannot allocate position");return 1;}
    int rc=lp_engine_lane_page(LP_CHESS,h,authority,snapshot,cancel,ctx,inspect_position,&read,err,cap);
    if(rc)lp_engine_positions_free(read.result,1);
    else{*out=read.result;*count=1;}
    return rc;
}

int32_t lp_engine_chess_explore(LpEngineHandle *h,const LpEnginePositionQuery *q,const char *snapshot,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancel,void *ctx,
    LpEnginePosition **out,int32_t *count,char *err,size_t cap){
    return positions(h,q,snapshot,authority,cancel,ctx,out,count,err,cap,0);
}

int32_t lp_engine_chess_position_audit(LpEngineHandle *h,const LpEnginePositionQuery *q,const char *snapshot,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancel,void *ctx,
    LpEnginePosition **out,int32_t *count,char *err,size_t cap){
    return positions(h,q,snapshot,authority,cancel,ctx,out,count,err,cap,1);
}
