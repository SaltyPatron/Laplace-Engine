#include "engine_abi.h"
#include "core/engine.h"
#include "ingest/structure.h"
#include <tree_sitter/api.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(LpEngineAstNode)==32 && offsetof(LpEngineAstNode,parent)==20 &&
               offsetof(LpEngineAstNode,error)==24 && sizeof(LpEngineAst)==32 &&
               offsetof(LpEngineAst,root_error)==24, "syntax ABI");

static uint16_t resolve_grammar(const char *name){
    /* The registry loads modules by basename. Do not accept a path or a
     * name that the registry would silently truncate. */
    char key[64];
    if(!name || !*name)return 0;
    size_t i=0;
    for(;name[i];i++){
        unsigned char c=(unsigned char)name[i];
        if(i>=sizeof key-1 || !((c>='a' && c<='z') || (c>='A' && c<='Z') ||
           (c>='0' && c<='9') || c=='_' || c=='-'))return 0;
        key[i]=c=='-'?'_':(char)c;
    }
    key[i]=0;
    return grammar_id_for(key);
}
int32_t lp_engine_has_grammar(const char *name){
    uint16_t id=resolve_grammar(name);
    return id && lp_tls_parser(id)!=NULL;
}
void lp_engine_ast_free(LpEngineAst *ast){
    if(!ast)return;
    free(ast->nodes);
    *ast=(LpEngineAst){0};
}
static int fail_parse(char *error,size_t cap,const char *message){
    if(error && cap)snprintf(error,cap,"%s",message);
    return 1;
}
int32_t lp_engine_parse_ast(const char *grammar,const uint8_t *source,size_t bytes,
                            LpEngineAst *out,char *error,size_t capacity){
    if(error && capacity)error[0]=0;
    if(!out)return fail_parse(error,capacity,"Missing AST output");
    *out=(LpEngineAst){0};
    if((!source && bytes) || bytes>UINT32_MAX)
        return fail_parse(error,capacity,"Invalid Tree-sitter source range");
    uint16_t id=resolve_grammar(grammar);
    TSParser *parser=id?lp_tls_parser(id):NULL;
    if(!parser)return fail_parse(error,capacity,"Grammar unavailable or incompatible");
    TSTree *tree=ts_parser_parse_string(parser,NULL,source?(const char *)source:"",(uint32_t)bytes);
    if(!tree)return fail_parse(error,capacity,"Tree-sitter could not parse source");
    TSNode root=ts_tree_root_node(tree);
    uint32_t count=ts_node_descendant_count(root);
    LpEngineAstNode *nodes=count?calloc(count,sizeof *nodes):NULL;
    if(!nodes){
        ts_tree_delete(tree);
        return fail_parse(error,capacity,"Cannot allocate syntax nodes");
    }
    out->nodes=nodes;
    out->root_error=ts_node_has_error(root);
    uint32_t parent=UINT32_MAX;
    TSTreeCursor cursor=ts_tree_cursor_new(root);
    for(;;){
        if(out->count>=count)goto invalid;
        TSNode n=ts_tree_cursor_current_node(&cursor);
        uint32_t i=out->count++;
        nodes[i]=(LpEngineAstNode){
            ts_node_type(n), ts_node_symbol(n), ts_node_start_byte(n), ts_node_end_byte(n), parent,
            ts_node_is_error(n), ts_node_is_missing(n), ts_node_is_named(n), ts_node_is_extra(n)
        };
        out->errors+=nodes[i].error;
        out->missing+=nodes[i].missing;
        out->named+=nodes[i].named;
        if(ts_tree_cursor_goto_first_child(&cursor)){parent=i;continue;}
        while(!ts_tree_cursor_goto_next_sibling(&cursor)){
            if(!ts_tree_cursor_goto_parent(&cursor))goto done;
            if(parent==UINT32_MAX)goto invalid;
            parent=nodes[parent].parent;
        }
    }
done:
    if(out->count!=count)goto invalid;
    ts_tree_cursor_delete(&cursor);
    ts_tree_delete(tree);
    return 0;
invalid:
    ts_tree_cursor_delete(&cursor);
    ts_tree_delete(tree);
    lp_engine_ast_free(out);
    return fail_parse(error,capacity,"Inconsistent Tree-sitter traversal");
}
