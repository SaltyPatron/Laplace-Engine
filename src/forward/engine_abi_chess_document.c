/* Chess responses share one leased snapshot across the HTTP, MCP and managed
 * transports. No socket, child process or global response buffer is involved. */
#include "engine_abi_reads.h"
#include "chess/chess_documents.h"

typedef void (*ChessRead)(ChessDocument *,const lp_json *);
static const struct { const char *operation; ChessRead read; } readers[]={
    {"chess_position",chess_read_position},
    {"chess_game_openings",chess_read_game_openings},
    {"chess_tablebase",chess_read_tablebase},
    {"chess_play",chess_read_play},
    {"chess_players",chess_read_players},
    {"chess_player",chess_read_player},
    {"chess_games",chess_read_games},
    {"chess_game",chess_read_game},
    {"chess_game_audit",chess_read_game_audit},
    {"chess_player_audit",chess_read_player_audit},
};

void chess_result(ChessDocument *c,int status,lp_buf *data){
    c->bytes=data->n;
    lp_buf_byte(data,0);
    c->output=malloc(c->bytes+1);
    if(c->output)memcpy(c->output,data->b,c->bytes+1);
    lp_buf_free(data);
    c->status=status;
}

void chess_answer(ChessDocument *c,int status,const char *text){
    c->output=strdup(text);
    c->bytes=strlen(text);
    c->status=status;
}

void chess_error(ChessDocument *c,int status,const char *message,const char *detail){
    lp_buf out={0};
    lp_buf_cstr(&out,"{\"error\":");
    lp_json_cstr(&out,message);
    if(detail && *detail){
        lp_buf_cstr(&out,",\"detail\":");
        lp_json_cstr(&out,detail);
    }
    lp_buf_byte(&out,'}');
    chess_result(c,status,&out);
}

const char *chess_optional_text(ChessDocument *c,const lp_json *doc,const char *key){
    if(lp_json_get(doc,LP_JSON_ROOT,key)==LP_JSON_NONE)return "";
    size_t bytes=0;
    const char *s=lp_json_get_str(doc,LP_JSON_ROOT,key,&bytes);
    if(s && !memchr(s,0,bytes))return s;
    chess_error(c,400,"expected a string without embedded NUL",key);
    return NULL;
}

typedef struct { ChessDocument doc; ChessRead read; } Request;
static int document_page(PGconn *pg,void *arg,char *error,size_t capacity){
    Request *req=arg;
    req->doc.pg=pg;
    req->read(&req->doc,req->doc.input);
    if(req->doc.output)return 1;
    if(!*error)snprintf(error,capacity,"Chess reader produced no document");
    return -1;
}

void lp_engine_chess_document_free(LpEngineChessDocument *answer){
    if(!answer)return;
    free(answer->json);
    *answer=(LpEngineChessDocument){0};
}

int32_t lp_engine_chess_document(LpEngineHandle *h,const char *operation,const char *input,
    const LpEngineAuthorityScope *scope,LpEngineCancelled cancel,void *ctx,
    LpEngineChessDocument *answer,char *error,size_t capacity){
    if(!answer || !error || capacity<2)return 2;
    *answer=(LpEngineChessDocument){0};
    *error=0;
    Request req={.doc={.source=input,.cancel=cancel,.cancel_context=ctx}};
    for(size_t i=0;operation && i<sizeof readers/sizeof *readers;i++)
        if(!strcmp(operation,readers[i].operation))req.read=readers[i].read;
    if(!req.read){snprintf(error,capacity,"Unknown chess operation");return 2;}
    lp_json *doc=input?lp_json_parse(input,strlen(input)):NULL;
    int rc=0;
    if(!doc || lp_json_kind(doc,LP_JSON_ROOT)!=LP_JSON_OBJECT)
        chess_error(&req.doc,400,"Expected a JSON object",NULL);
    else{
        req.doc.input=doc;
        /* Syzygy supplies the verdict. This reader reports database=false
         * and null claims when the optional testimony is unavailable. */
        rc=lp_engine_evidence_page(LP_CHESS,h,scope,NULL,cancel,ctx,document_page,&req,
                                   req.read==chess_read_tablebase,error,capacity);
    }
    if(doc)lp_json_free(doc);
    if(rc || !req.doc.output){free(req.doc.output);return rc?rc:1;}
    *answer=(LpEngineChessDocument){req.doc.output,req.doc.bytes,req.doc.status};
    return 0;
}
