/* Firmware relation resolution, content-addressed IDs, and CLI inspection. */
#include "query.h"
#include "laplace/os.h"
#include "laplace/highway.h"
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const OPS[FW_OPS] = { "hop", "search", "translate", "follows", "pull" };
static int fw_fail(char *err, size_t err_cap, int code, const char *fmt, ...){
    if (err && err_cap) {
        va_list ap; va_start(ap, fmt);
        vsnprintf(err, err_cap, fmt, ap);
        va_end(ap);
    }
    return code;
}

int firmware_relation_id(lp_text *c,const char *path,const char *name,lp_id *out,char *err,size_t err_cap){
    const char *text = name;
    if (!strncmp(name,"@id:",4)) {
        if (strlen(name+4)==32 && lp_id_unhex(name+4,out)) return 0;
        return fw_fail(err,err_cap,2,"%s: invalid relation handle %s\n",path,name);
    }
    if (name[0] == '@') {
        const char *slash = strchr(name + 1, '/');
        if (!slash || slash == name + 1 || !slash[1])
            return fw_fail(err, err_cap, 2, "%s: invalid relation reference %s; use @RECIPE/FIELD\n", path, name);
        size_t rlen = (size_t)(slash - name - 1);
        char rname[64];
        text = NULL;
        if (rlen < sizeof rname) {
            memcpy(rname, name + 1, rlen);
            rname[rlen] = 0;
            const Recipe *r = recipe_load_declaration(laplace_recipes(), rname);
            if (r) text = say_relation(r, slash + 1);
        }
        if (!text)
            return fw_fail(err, err_cap, 2, "%s: %s does not name a loaded recipe's declared relation\n", path, name);
    }
    *out = entity_named(c, text, NULL, 0, NULL).id;
    return 0;
}

static int firmware_name_chk(lp_text *c,const Firmware *fw,const char *name,lp_id *out,char *err,size_t err_cap){
    return firmware_relation_id(c,fw->path,name,out,err,err_cap);
}

const char *firmware_internal_bank(const Firmware *fw, const lp_highway *hw, const lp_id *id){
    if (!hw || !fw->ninternal_bank) return NULL;
    const lp_bank *bank = lp_highway_bank_of(hw, id, NULL);
    if (!bank) return NULL;
    for (int i = 0; i < fw->ninternal_bank; i++)
        if (bank == lp_highway_bank(hw, fw->internal_bank[i])) return fw->internal_bank[i];
    return NULL;
}

int firmware_collect_internal(const Firmware *fw,const lp_highway *hw,lp_idmap *ids){
    for (int i=0;i<fw->ninternal_bank;i++) {
        const lp_bank *bank=hw ? lp_highway_bank(hw,fw->internal_bank[i]) : NULL;
        if (!bank) return 0;
        for (uint32_t j=0;j<bank->list->count;j++)
            lp_idmap_put(ids,&lp_highway_at(hw,bank->list,j)->id,NULL);
    }
    return 1;
}

int firmware_loss_exclusions(const Firmware *fw,lp_idmap *ids){
    if (fw->loss_exclude_refused)
        for (int i=0;i<fw->nrefuse_predicate;i++) lp_idmap_put(ids,fw->id.refuse+i,NULL);
    return !fw->loss_exclude_internal || !fw->ninternal_bank ||
           firmware_collect_internal(fw,lp_highway_map(NULL),ids);
}

void firmware_standalone_predicates(const Firmware *fw,lp_idmap *middle){
    if (fw->nonly_predicate) {
        for (int i=0;i<fw->nonly_predicate;i++) lp_idmap_put(middle,fw->id.only+i,NULL);
    } else {
        for (int i=0;i<fw->nsense_predicate;i++) lp_idmap_put(middle,fw->id.sense_rel+i,NULL);
        for (int i=0;i<fw->ngloss_predicate;i++) lp_idmap_put(middle,fw->id.gloss_rel+i,NULL);
        for (int i=0;i<fw->nlabel_predicate;i++) lp_idmap_put(middle,fw->id.label_rel+i,NULL);
        for (int i=0;i<fw->nresponse_predicate;i++) lp_idmap_put(middle,fw->id.response_rel+i,NULL);
        for (int i=0;i<fw->nup;i++) lp_idmap_put(middle,fw->id.up+i,NULL);
        for (int i=0;i<fw->nalt;i++) if (fw->nchain[i]) lp_idmap_put(middle,fw->id.chain[i],NULL);
    }
}

int firmware_ids_checked(Firmware *fw, char *err, size_t err_cap){
    if (fw->id.ready) return 0;
    lp_text *c = lp_text_new(lp_tier0_map(NULL));
    if (!c) return fw_fail(err, err_cap, 1, "cannot open ICU's break iterators\n");
    #define NAMED(name) (entity_named(c, (name), NULL, 0, NULL).id)
    int rc = 0;
    if (fw->ninternal_bank || fw->nrequire_mask || fw->nforbid_mask) {
        const lp_highway *hw = lp_highway_map(NULL);
        for (int i = 0; i < fw->ninternal_bank; i++) {
            if (!hw || !lp_highway_bank(hw, fw->internal_bank[i])) {
                lp_text_free(c);
                return fw_fail(err, err_cap, 2, "%s: highway bank unavailable: %s\n", fw->path, fw->internal_bank[i]);
            }
        }
        lp_mask256_zero(&fw->id.require_mask_bits);
        lp_mask256_zero(&fw->id.forbid_mask_bits);
        for (int kind = 0; kind < 2; kind++) {
            int n = kind == 0 ? fw->nrequire_mask : fw->nforbid_mask;
            lp_mask256 *dst = kind == 0 ? &fw->id.require_mask_bits : &fw->id.forbid_mask_bits;
            for (int i = 0; i < n; i++) {
                const char *bn = kind == 0 ? fw->require_mask_bank[i] : fw->forbid_mask_bank[i];
                const char *vn = kind == 0 ? fw->require_mask_val[i] : fw->forbid_mask_val[i];
                const lp_bank *bk = hw ? lp_highway_bank(hw, bn) : NULL;
                if (!bk || !bk->list) {
                    lp_text_free(c);
                    return fw_fail(err, err_cap, 2, "%s: unknown mask bank: %s\n", fw->path, bn);
                }
                int32_t slot = -1;
                for (uint32_t s = 0; s < bk->list->count; s++) {
                    const char *id_str = lp_highway_identifier(hw, bk->list, s);
                    if (id_str && !strcmp(id_str, vn)) { slot = (int32_t)s; break; }
                }
                if (slot < 0 || !lp_mask256_put(dst, bk, (uint32_t)slot)) {
                    lp_text_free(c);
                    return fw_fail(err, err_cap, 2, "%s: unknown value %s in mask bank %s\n", fw->path, vn, bn);
                }
            }
        }
    }
    for (int i = 0; !rc && i < fw->nframe; i++)
        rc = firmware_name_chk(c, fw, fw->frame[i], &fw->id.frame[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nagreement; i++)
        rc = firmware_name_chk(c, fw, fw->agreement[i], &fw->agreement_ids[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nrole_frame; i++)
        rc = firmware_name_chk(c, fw, fw->role_frame[i], &fw->role_frame_ids[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nrole_pred_class; i++)
        rc = firmware_name_chk(c, fw, fw->role_pred_class[i], &fw->role_pred_class_ids[i], err, err_cap);
    if (!rc && fw->declaration_relation[0])
        rc = firmware_name_chk(c, fw, fw->declaration_relation, &fw->id.declaration_relation, err, err_cap);
    for (int i = 0; !rc && i < fw->nrefuse_predicate; i++)
        rc = firmware_name_chk(c,fw,fw->refuse_predicate[i],&fw->id.refuse[i],err,err_cap);
    for (int i = 0; !rc && i < fw->nonly_predicate; i++)
        rc = firmware_name_chk(c,fw,fw->only_predicate[i],&fw->id.only[i],err,err_cap);
    for (int i = 0; i < fw->nrefuse_witness; i++) fw->id.refuse_witness[i] = NAMED(fw->refuse_witness[i]);
    for (int i=0;!rc && i<fw->nproperty;i+=2) {
        const lp_highway *hw=lp_highway_map(NULL);
        int slot=i/2;
        const char *spec=fw->property[i+1];
        fw->slot[slot].any_subject=!strcmp(fw->property[i],"*");
        fw->slot[slot].subjects=hw && !fw->slot[slot].any_subject ? lp_highway_list(hw,fw->property[i]) : NULL;
        if (fw->slot[slot].any_subject && (!strncmp(spec,"axis:",5) || !strncmp(spec,"value:",6)))
            rc=fw_fail(err,err_cap,2,"%s: untyped property requires an explicit predicate\n",fw->path);
        else if (!fw->slot[slot].subjects && !fw->slot[slot].any_subject)
            rc=fw_fail(err,err_cap,2,"%s: unknown property subject list %s\n",fw->path,fw->property[i]);
        else if (!strncmp(spec,"axis:",5)) {
            char *end=NULL;
            long pos=strtol(spec+5,&end,10);
            if (pos<2 || pos>=INT_MAX || !end || *end!=':' ||
                !(fw->slot[slot].axis=lp_highway_list(hw,end+1)))
                rc=fw_fail(err,err_cap,2,"%s: expected axis:POSITION:LIST, got %s\n",fw->path,spec);
            else fw->slot[slot].position=(size_t)pos;
        } else {
            fw->slot[slot].binary=!strncmp(spec,"value:",6);
            if (fw->slot[slot].binary) spec+=6;
            if (!*spec) rc=fw_fail(err,err_cap,2,"%s: empty property value\n",fw->path);
            else rc=firmware_name_chk(c,fw,spec,&fw->slot[slot].predicate,err,err_cap);
        }
    }
    for (int i = 0; !rc && i < fw->nlateral_relation; i++) rc = firmware_name_chk(c, fw, fw->lateral_relation[i], &fw->id.lateral[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nspecialize_relation; i++) rc = firmware_name_chk(c, fw, fw->specialize_relation[i], &fw->id.specialize[i], err, err_cap);
    for (int i = 0; !rc && i < fw->ngeneralize_relation; i++) rc = firmware_name_chk(c, fw, fw->generalize_relation[i], &fw->id.generalize[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nattribute_predicate; i++) rc = firmware_name_chk(c, fw, fw->attribute_predicate[i], &fw->id.attribute[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nread; i++) rc = firmware_name_chk(c, fw, fw->read_name[i], &fw->read_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nrivalry_prominence; i++) rc = firmware_name_chk(c, fw, fw->rivalry_prominence[i], &fw->id.rivalry_prominence[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nrivalry_exclusive; i++) rc = firmware_name_chk(c, fw, fw->rivalry_exclusive[i], &fw->id.rivalry_exclusive[i], err, err_cap);
    for (int i = 0; !rc && i < fw->ntaxonomic_equiv; i++) rc = firmware_name_chk(c, fw, fw->taxonomic_equiv[i], &fw->id.taxonomic_equiv[i], err, err_cap);
    for (int i = 0; !rc && i < fw->ntaxonomic_isa; i++) rc = firmware_name_chk(c, fw, fw->taxonomic_isa[i], &fw->id.taxonomic_isa[i], err, err_cap);
    for (int i = 0; !rc && i < fw->ntaxonomic_sub; i++) rc = firmware_name_chk(c, fw, fw->taxonomic_sub[i], &fw->id.taxonomic_sub[i], err, err_cap);
    for (int i = 0; i < fw->nnegate; i++) fw->id.negate[i] = NAMED(fw->negate[i]);
    for (int i = 0; !rc && i < fw->nnegate_relation; i++) rc = firmware_name_chk(c, fw, fw->negate_relation[i], &fw->id.negate_relation[i], err, err_cap);
    for (int i = 0; i < fw->nscope_stop; i++) fw->id.scope_stop[i] = NAMED(fw->scope_stop[i]);
    for (int i = 0; !rc && i < fw->nweigh; i++) rc = firmware_name_chk(c, fw, fw->weigh_name[i], &fw->id.weigh[i], err, err_cap);
    if (fw->role_by[0]) fw->id.role_by = NAMED(fw->role_by);
    for (int i = 0; i < fw->nrole; i++) fw->id.role[i] = NAMED(fw->role_name[i]);
    for (int a = 0; !rc && a < fw->nalt; a++)
        for (int i = 0; !rc && i < fw->nchain[a]; i++)
            rc = firmware_name_chk(c, fw, fw->chain[a][i], &fw->id.chain[a][i], err, err_cap);
    /* An explicit answer chain may navigate an internal bank, but may
     * not designate that same relation as its answer-producing step. */
    for (int a = 0; !rc && fw->ninternal_bank && a < fw->nalt; a++) {
        int last = fw->nchain[a] - 1;
        if (last < 0) continue;
        const lp_highway *hw = lp_highway_map(NULL);
        const char *name = firmware_internal_bank(fw, hw, &fw->id.chain[a][last]);
        if (name) rc = fw_fail(err, err_cap, 2, "%s: chain ends in internal bank %s\n", fw->path, name);
    }
    for (int i = 0; !rc && i < fw->nup; i++)
        rc = firmware_name_chk(c, fw, fw->up[i], &fw->id.up[i], err, err_cap);
    for (int i = 0; !rc && i < fw->ngloss_predicate; i++)
        rc = firmware_name_chk(c, fw, fw->gloss_predicate[i], &fw->id.gloss_rel[i], err, err_cap);
    for (int i = 0; !rc && i < fw->ngloss_reading; i++)
        rc = firmware_name_chk(c, fw, fw->gloss_reading[i], &fw->gloss_reading_id[i], err, err_cap);
    if (!rc && (!!fw->nsubclass_reading != !!fw->nsubclass_link))
        rc = fw_fail(err,err_cap,2,"%s: subclass_reading and subclass_link must be declared together\n",fw->path);
    for (int i = 0; !rc && i < fw->nsubclass_reading; i++)
        rc = firmware_name_chk(c, fw, fw->subclass_reading[i], &fw->subclass_reading_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->ncopula_arc; i++)
        rc = firmware_name_chk(c, fw, fw->copula_arc[i], &fw->copula_arc_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->ncatalog_type; i++)
        rc = firmware_name_chk(c, fw, fw->catalog_type[i], &fw->catalog_type_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->ncatalog_start; i++)
        rc = firmware_name_chk(c, fw, fw->catalog_start[i], &fw->catalog_start_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nobservation_witness; i++)
        rc = firmware_name_chk(c, fw, fw->observation_witness[i], &fw->observation_witness_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->ncatalog_end; i++)
        rc = firmware_name_chk(c, fw, fw->catalog_end[i], &fw->catalog_end_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nsubclass_link; i++)
        rc = firmware_name_chk(c, fw, fw->subclass_link[i], &fw->subclass_link_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->ntranslate_reading; i++)
        rc = firmware_name_chk(c, fw, fw->translate_reading[i], &fw->translate_reading_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nprovenance_reading; i++)
        rc = firmware_name_chk(c, fw, fw->provenance_reading[i], &fw->provenance_reading_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nlabel_reading; i++)
        rc = firmware_name_chk(c, fw, fw->label_reading[i], &fw->label_reading_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nprovenance_predicate; i++)
        rc = firmware_name_chk(c, fw, fw->provenance_predicate[i], &fw->id.provenance_pred[i], err, err_cap);
    for (int i = 0; !rc && i < fw->narith_sub; i++)
        rc = firmware_name_chk(c, fw, fw->arith_sub[i], &fw->arith_sub_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->narith_add; i++)
        rc = firmware_name_chk(c, fw, fw->arith_add[i], &fw->arith_add_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->narith_mul; i++)
        rc = firmware_name_chk(c, fw, fw->arith_mul[i], &fw->arith_mul_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->narith_currency; i++)
        rc = firmware_name_chk(c, fw, fw->arith_currency[i], &fw->arith_currency_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->narith_freq; i++)
        rc = firmware_name_chk(c, fw, fw->arith_freq[i], &fw->arith_freq_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->narith_hour; i++)
        rc = firmware_name_chk(c, fw, fw->arith_hour[i], &fw->arith_hour_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->narith_ratio; i++)
        rc = firmware_name_chk(c, fw, fw->arith_ratio[i], &fw->arith_ratio_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->ntransfer_acquire; i++)
        rc = firmware_name_chk(c, fw, fw->transfer_acquire[i], &fw->transfer_acquire_id[i], err, err_cap);
    for (int i = 0; !rc && i < fw->ntransfer_release; i++)
        rc = firmware_name_chk(c, fw, fw->transfer_release[i], &fw->transfer_release_id[i], err, err_cap);
    for (int i=0;!rc && i<fw->nchess_concepts;i++)
        rc=firmware_name_chk(c,fw,fw->chess_concepts[i],&fw->chess_concept_id[i],err,err_cap);
    for (int i=0;!rc && i<fw->nchess_context;i++)
        rc=firmware_name_chk(c,fw,fw->chess_context[i],&fw->chess_context_id[i],err,err_cap);
    for (int i=0;!rc && i<fw->nchess_queenside;i++)
        rc=firmware_name_chk(c,fw,fw->chess_queenside[i],&fw->chess_queenside_id[i],err,err_cap);
    for (int i=0;!rc && i<fw->nchess_kingside;i++)
        rc=firmware_name_chk(c,fw,fw->chess_kingside[i],&fw->chess_kingside_id[i],err,err_cap);
    for (int i = 0; !rc && i < fw->npolar; i++)
        rc = firmware_name_chk(c,fw,fw->polar[i],&fw->polar_id[i],err,err_cap);
    if (!rc && (fw->npolar_evidence==3 || fw->npolar_evidence==4)){
        lp_id feature[2]={NAMED(fw->polar_evidence[0]),NAMED(fw->polar_evidence[1])};
        lp_id_compose(feature,2,&fw->comparative_feature_id);
        rc=firmware_name_chk(c,fw,fw->polar_evidence[2],&fw->example_relation_id,err,err_cap);
        if (!rc && fw->npolar_evidence==4) {
            lp_id sup_feat[2]={NAMED(fw->polar_evidence[0]),NAMED(fw->polar_evidence[3])};
            lp_id_compose(sup_feat,2,&fw->superlative_feature_id);
        }
    }
    for (int i=0;!rc && i<fw->npolar_terminals;i++)
        rc=firmware_name_chk(c,fw,fw->polar_terminals[i],fw->polar_terminal_id+i,err,err_cap);
    if (!rc && fw->nkinship_gender==3) {
        lp_id feature[2]={NAMED(fw->kinship_gender[0]),{{0}}};
        for (int i=0;!rc && i<2;i++) {
            feature[1]=NAMED(fw->kinship_gender[i+1]);
            lp_id_compose(feature,2,fw->kinship_gender_id+i);
        }
    }
    if (!rc && fw->ngenitive==3) {
        lp_id feature[2]={NAMED(fw->genitive[0]),NAMED(fw->genitive[1])};
        lp_id_compose(feature,2,&fw->genitive_feature_id);
        fw->genitive_relation_id=NAMED(fw->genitive[2]);
    }
    if (!rc && fw->npossessive_feature == 2) {
        lp_id pf[2] = { NAMED(fw->possessive_feature[0]), NAMED(fw->possessive_feature[1]) };
        lp_id_compose(pf, 2, &fw->possessive_feature_id);
    }
    if (!rc && fw->narticle_feature == 2) {
        lp_id af[2] = { NAMED(fw->article_feature[0]), NAMED(fw->article_feature[1]) };
        lp_id_compose(af, 2, &fw->article_feature_id);
    }
    if (!rc && fw->nabbr_feature == 2) {
        lp_id bf[2] = { NAMED(fw->abbr_feature[0]), NAMED(fw->abbr_feature[1]) };
        lp_id_compose(bf, 2, &fw->abbr_feature_id);
    }
    for (int i = 0; !rc && i < fw->nkinship; i++)
        rc = firmware_name_chk(c, fw, fw->kinship[i].concept, &fw->kinship[i].concept_id, err, err_cap);
    if (!rc && fw->self_name[0]) fw->id.self_entity = NAMED(fw->self_name);
    if (!rc && fw->nperspective == 4) {
        lp_id p2[2] = { NAMED(fw->perspective[0]), NAMED(fw->perspective[1]) };
        lp_id p1[2] = { NAMED(fw->perspective[2]), NAMED(fw->perspective[3]) };
        lp_id_compose(p2, 2, &fw->id.perspective_addressee);
        lp_id_compose(p1, 2, &fw->id.perspective_speaker);
    }
    for (int i = 0; !rc && i < fw->nactivity; i++)
        rc = firmware_name_chk(c, fw, fw->activity[i], &fw->id.activity[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nsense_predicate; i++)
        rc = firmware_name_chk(c, fw, fw->sense_predicate[i], &fw->id.sense_rel[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nlabel_predicate; i++)
        rc = firmware_name_chk(c, fw, fw->label_predicate[i], &fw->id.label_rel[i], err, err_cap);
    for (int i = 0; !rc && i < fw->nresponse_predicate; i++)
        rc = firmware_name_chk(c, fw, fw->response_predicate[i], &fw->id.response_rel[i], err, err_cap);
    for (int i = 0; i < 2; i++) if (fw->language[i][0]) fw->id.language[i] = NAMED(fw->language[i]);
    if (fw->prevalence[0] && !fw->prevalence_pair) fw->id.prevalence = NAMED(fw->prevalence);
    #undef NAMED
    if (!rc) rc=firmware_source_image(fw,c,&fw->id.image_id,err,err_cap);
    lp_text_free(c);
    if (!rc) fw->id.ready = 1;
    return rc;
}

const Firmware *firmware_ids(Firmware *fw){
    char err[1024] = "";
    int rc = firmware_ids_checked(fw, err, sizeof err);
    if (rc) { fputs(err, stderr); exit(rc); }
    return fw;
}

double firmware_relation_weight(const Firmware *fw, const lp_id *rel){
    if (!fw || !rel || !fw->id.ready || fw->nweigh <= 0) return 1.0;
    double w = 1.0;
    int matched = 0;
    /* Later declarations in personality profiles override shared substrate defaults. */
    for (int i = 0; i < fw->nweigh; i++) {
        if (lp_id_eq(rel, &fw->id.weigh[i])) {
            w = fw->weigh[i];
            matched = 1;
        }
    }
    return matched ? w : 1.0;
}

double firmware_claim_weight(const Firmware *fw, const lp_highway *hw,
                             const lp_id *subj, const lp_id *rel, const lp_id *obj){
    double wr = rel ? firmware_relation_weight(fw, rel) : 1.0;
    if (!hw) return wr;
    int32_t ss = subj ? lp_highway_id_stratum(hw, subj) : LP_STRATUM_UNCLASSIFIED;
    int32_t so = obj  ? lp_highway_id_stratum(hw, obj)  : LP_STRATUM_UNCLASSIFIED;
    double ws = lp_highway_stratum_weight(ss);
    double wo = lp_highway_stratum_weight(so);
    double endpoint_factor = ws > wo ? (0.5 * ws + 0.5 * wo) : (0.5 * wo + 0.5 * ws);
    /* Normalize around ordinary content endpoints (0.85) so top highway strata
     * (ili/language = 1.0, frame = 0.96, Synset = 0.93) earn priority without
     * exceeding 1.0, while legacy tags / syntax roles attenuate sharply. */
    double norm = endpoint_factor / 0.85;
    if (norm > 1.0) norm = 0.92 + 0.08 * ((endpoint_factor - 0.85) / 0.15);
    double out = wr * norm;
    return out > 1.0 ? 1.0 : (out < 0.0 ? 0.0 : out);
}


static void binding_json(FILE *report,const char *name, const lp_id *id){
    char hex[33]; lp_id_hex(id, hex); fputs("{\"name\":", report); lp_fput_json(report, name);
    fprintf(report,",\"entity\":\"%s\"}", hex);
}

static void json_str_list(FILE *report,const char *key, const char (*items)[96], int n){
    fprintf(report,",\"%s\":[", key);
    for (int i = 0; i < n; i++) {
        if (i) fputc(',',report);
        lp_fput_json(report, items[i]);
    }
    fputc(']',report);
}

static void json_handles(FILE *report,const char *name,const lp_idmap *ids){
    fprintf(report,",\"%s\":[",name);
    for (size_t i=0;i<lp_idmap_count(ids);i++) {
        char hex[33];
        lp_id_hex(lp_idmap_key(ids,i),hex);
        fprintf(report,"%s\"%s\"",i?",":"",hex);
    }
    fputc(']',report);
}

int lp_query_firmware(PGconn *leased,FILE *report,int argc,char **argv){
    (void)leased;
    const char *path = NULL, *operation = "pull";
    const char *routes = NULL;
    int want_json = 0;
    int a = opts(argc, argv, (const Opt[]){ { .flag="--firmware", .kind='s', .at=&path },
        { .flag="--operation", .kind='s', .at=&operation },
        { .flag="--routes", .kind='s', .at=&routes },
        { .flag="--json", .kind='b', .at=&want_json }, { 0 } });
    int op = 0; while (op < FW_OPS && strcmp(OPS[op], operation)) op++;
    if (a != argc || op == FW_OPS || (routes && op != FW_PULL)) { fprintf(stderr, "usage: laplace firmware [--firmware FILE] [--operation hop|search|translate|follows|pull] [--routes FILE (pull only)] [--json]\n"); return 2; }
    Firmware fw = firmware_for(path, op); if(!T0)tier0_open(NULL); firmware_ids(&fw);
    if (routes && firmware_routes(&fw,routes)) return 1;
    return firmware_report(report,&fw,op,operation,want_json);
}

int firmware_report(FILE *report,const Firmware *fw,int op,const char *operation,int want_json){
    static const char *const SHAPES[] = { "frechet", "outliers", "dtw", "edr", "sub", "hausdorff" };
    static const char *const TIES[] = { "first", "draw", "ask" };
    char fid[33]; lp_id_hex(&fw->id.image_id, fid);
    fprintf(report,"{\"firmware_id\":\"%s\"", fid);
    if (want_json && op==FW_PULL) {
        lp_idmap *selectors=lp_idmap_new();
        if (!firmware_loss_exclusions(fw,selectors)) {
            lp_idmap_free(selectors);
            fputs("Cannot resolve salience predicate exclusions\n",stderr);
            return 1;
        }
        json_handles(report,"loss_excluded_ids",selectors);
        lp_idmap_clear(selectors);
        firmware_standalone_predicates(fw,selectors);
        json_handles(report,"standalone_predicate_ids",selectors);
        lp_idmap_free(selectors);
    }
    if(fw->discovery_rounds) fprintf(report,",\"discovery_rounds\":%d",fw->discovery_rounds);
    if(fw->discover) fprintf(report,",\"discover\":\"%s\"",fw->discover_paths?"children":"text");
    if(fw->contrast_relation[0]){
        fputs(",\"contrast_relation\":",report);lp_fput_json(report,fw->contrast_relation);
        fputs(",\"contrast_object\":",report);lp_fput_json(report,fw->contrast_object);
        fprintf(report,",\"contrast_controls\":%s",fw->contrast_controls?"true":"false");
    }
    if (want_json) { fputs(",\"path\":", report); lp_fput_json(report, fw->path); }
    fputs(",\"operation\":", report); lp_fput_json(report, operation);
    fprintf(report,",\"k\":%.17g,\"lambda\":%.17g,\"domain_penalty\":%.17g,\"witness_decay\":%.17g,\"confidence_floor\":%.17g,\"fan\":",
           fw->k,fw->lambda,fw->domain_penalty,fw->witness_decay,fw->confidence_floor);
    if (!fw->fan) fputs("null",report);
    else fprintf(report,"%d",fw->fan);
    fprintf(report,",\"hops\":%d,\"fact\":%.17g,\"emit\":%d,\"enough\":%.17g",fw->hops,fw->fact,fw->emit,fw->enough);
    fprintf(report,",\"top_within\":%.17g,\"order\":\"%s\",\"shape\":\"%s\",\"shape_n\":%.17g",
           fw->top_within, fw->order_witness ? "witness" : "standing",
           (fw->shape >= 0 && fw->shape < 6) ? SHAPES[fw->shape] : "frechet", fw->shape_n);
    fprintf(report,",\"walks\":%d,\"steps\":%d,\"walk_fan\":",fw->walks,fw->steps);
    if (fw->walk_fan) fprintf(report,"%d",fw->walk_fan); else fputs("null",report);
    fputs(",\"nearest\":",report);
    if (fw->nearest>=0) fprintf(report,"%d",fw->nearest); else fputs("null",report);
    fprintf(report,",\"rounds\":%d,\"breadth\":%d",fw->rounds,fw->breadth);
    fprintf(report,",\"evidence_layers\":%s",fw->evidence_layers?"true":"false");
    fprintf(report,",\"restart\":%.17g,\"sure\":%.17g,\"lift\":%.17g,\"tie\":\"%s\",\"seed\":\"%s\"",
           fw->restart, fw->sure, fw->lift,
           (fw->tie >= 0 && fw->tie < 3) ? TIES[fw->tie] : "first",
           fw->seed_session ? "session" : "observation");
    fprintf(report,",\"ooda_rounds\":%d,\"salience_floor\":%.17g,\"multi_tier\":%s,\"combine_clauses\":%s",
           fw->ooda_rounds, fw->salience_floor,
           fw->multi_tier ? "true" : "false", fw->combine_clauses ? "true" : "false");
    fputs(",\"prevalence\":", report); lp_fput_json(report, fw->prevalence);
    fputs(",\"role_by\":", report); lp_fput_json(report, fw->role_by);
    fputs(",\"up\":[", report);
    for (int i=0; i<fw->nup; i++) { if (i) fputc(',',report); binding_json(report,fw->up[i], &fw->id.up[i]); }
    fputs("],\"chains\":[", report);
    for (int a_=0; a_<fw->nalt; a_++) { if (a_) fputc(',',report); fputc('[',report);
        for (int i=0; i<fw->nchain[a_]; i++) { if (i) fputc(',',report); binding_json(report,fw->chain[a_][i], &fw->id.chain[a_][i]); }
        fputc(']',report); }
    fputs("],\"frames\":[", report);
    for (int i = 0; i < fw->nframe; i++) { if (i) fputc(',',report); lp_fput_json(report, fw->frame[i]); }
    fputs("],\"agreement\":[", report);
    for (int i = 0; i < fw->nagreement; i++) { if (i) fputc(',',report); lp_fput_json(report, fw->agreement[i]); }
    fputs("],\"elect\":[", report);
    for (int i = 0; i < fw->nelect; i++) { if (i) fputc(',',report); lp_fput_json(report, lp_election_key[fw->elect[i]]); }
    fputs("],\"internal_banks\":[", report);
    for (int i = 0; i < fw->ninternal_bank; i++) { if (i) fputc(',',report); lp_fput_json(report, fw->internal_bank[i]); }
    fputc(']',report);
    fprintf(report,",\"loss_exclude_refused\":%s,\"loss_exclude_internal\":%s",
           fw->loss_exclude_refused?"true":"false",fw->loss_exclude_internal?"true":"false");
    json_str_list(report,"refuse_predicate", fw->refuse_predicate, fw->nrefuse_predicate);
    json_str_list(report,"only_predicate", fw->only_predicate, fw->nonly_predicate);
    json_str_list(report,"refuse_witness", fw->refuse_witness, fw->nrefuse_witness);
    json_str_list(report,"property", fw->property, fw->nproperty);
    json_str_list(report,"lateral_relation", fw->lateral_relation, fw->nlateral_relation);
    json_str_list(report,"negate", fw->negate, fw->nnegate);
    json_str_list(report,"negate_relation", fw->negate_relation, fw->nnegate_relation);
    json_str_list(report,"scope_stop", fw->scope_stop, fw->nscope_stop);
    json_str_list(report,"gloss_predicate", fw->gloss_predicate, fw->ngloss_predicate);
    json_str_list(report,"gloss_reading", fw->gloss_reading, fw->ngloss_reading);
    json_str_list(report,"subclass_reading", fw->subclass_reading, fw->nsubclass_reading);
    json_str_list(report,"subclass_link", fw->subclass_link, fw->nsubclass_link);
    json_str_list(report,"copula_arc", fw->copula_arc, fw->ncopula_arc);
    json_str_list(report,"catalog_type", fw->catalog_type, fw->ncatalog_type);
    json_str_list(report,"catalog_start", fw->catalog_start, fw->ncatalog_start);
    json_str_list(report,"observation_witness", fw->observation_witness, fw->nobservation_witness);
    json_str_list(report,"catalog_end", fw->catalog_end, fw->ncatalog_end);
    fprintf(report,",\"loss_claim_endpoints\":%s",fw->loss_claim_endpoints?"true":"false");
    fprintf(report,",\"loss_windows\":%s",fw->loss_windows?"true":"false");
    fprintf(report,",\"loss_inline_windows\":%s",fw->loss_inline_windows?"true":"false");
    fprintf(report,",\"standalone_readings\":%s",fw->standalone_readings?"true":"false");
    json_str_list(report,"translate_reading", fw->translate_reading, fw->ntranslate_reading);
    json_str_list(report,"provenance_reading", fw->provenance_reading, fw->nprovenance_reading);
    json_str_list(report,"label_reading", fw->label_reading, fw->nlabel_reading);
    json_str_list(report,"provenance_predicate", fw->provenance_predicate, fw->nprovenance_predicate);
    fprintf(report,",\"window\":%d,\"self\":", fw->window);
    lp_fput_json(report, fw->self_name);
    json_str_list(report,"sense_predicate", fw->sense_predicate, fw->nsense_predicate);
    json_str_list(report,"activity", fw->activity, fw->nactivity);
    fputs(",\"weigh\":[", report);
    for (int i = 0; i < fw->nweigh; i++) {
        if (i) fputc(',',report);
        fputs("{\"name\":", report); lp_fput_json(report, fw->weigh_name[i]);
        fprintf(report,",\"weight\":%.17g}", fw->weigh[i]);
    }
    fputs("],\"roles\":[", report);
    for (int i = 0; i < fw->nrole; i++) {
        if (i) fputc(',',report);
        fputs("{\"name\":", report); lp_fput_json(report, fw->role_name[i]);
        fprintf(report,",\"weight\":%.17g}", fw->role[i]);
    }
    fputs("],\"require_mask\":[", report);
    for (int i = 0; i < fw->nrequire_mask; i++) {
        if (i) fputc(',',report);
        fputs("{\"bank\":", report); lp_fput_json(report, fw->require_mask_bank[i]);
        fputs(",\"value\":", report); lp_fput_json(report, fw->require_mask_val[i]); fputc('}',report);
    }
    fputs("],\"forbid_mask\":[", report);
    for (int i = 0; i < fw->nforbid_mask; i++) {
        if (i) fputc(',',report);
        fputs("{\"bank\":", report); lp_fput_json(report, fw->forbid_mask_bank[i]);
        fputs(",\"value\":", report); lp_fput_json(report, fw->forbid_mask_val[i]); fputc('}',report);
    }
    fprintf(report,"],\"min_tier\":%d,\"max_tier\":%d,\"verifier\":", fw->min_tier, fw->max_tier);
    lp_fput_json(report, fw->verifier[0] ? fw->verifier : "none");
    fputs("}\n",report); return 0;
}
int cmd_firmware(int argc,char **argv){return lp_query_firmware(NULL,stdout,argc,argv);}

const char *const lp_election_key[FW_E_KEYS] = {
    "grounds", "continuity", "agree", "cooccur", "walks", "shape", "confidence", "shared", "heads", "lexical", "bindings"
};

void firmware_say(const Firmware *fw, int op){
    printf("firmware   %s   for %s: k %g, lambda %g, fan ",fw->path,OPS[op],fw->k,fw->lambda);
    if (op==FW_SEARCH && !fw->fan) fputs("cost-bounded",stdout);
    else if (!fw->fan) fputs("all",stdout);
    else printf("%d",fw->fan);
    printf(", hops %d, top %s",fw->hops,fw->top_within > 0 ? "within" : "always");
    if (fw->top_within > 0) printf(" %g", fw->top_within);
    if (fw->fact <= 1.0) printf(", a fact at trust %g", fw->fact);
    if (fw->nrefuse_predicate) { printf(", refuses"); for (int i = 0; i < fw->nrefuse_predicate; i++) printf(" %s", fw->refuse_predicate[i]); }
    if (fw->ninternal_bank) {
        printf(", internal banks");
        for (int i = 0; i < fw->ninternal_bank; i++) printf(" %s", fw->internal_bank[i]);
    }
    if (fw->nweigh) printf(", weighs %d kinds of strand", fw->nweigh);
    if (op == FW_PULL) {
        static const char *T[] = { "first", "draw", "ask" };
        printf(", rounds %d of breadth %d, walks %d of %d steps",fw->rounds,fw->breadth,fw->walks,fw->steps);
        if (fw->walk_fan) printf(" (worker block at most %d)",fw->walk_fan);
        else fputs(" (automatic worker blocks)",stdout);
        if (fw->nearest>0) printf(", approximate centroid shortlist %d",fw->nearest);
        else fputs(fw->nearest ? ", direct curve comparison" : ", form disabled",stdout);
        printf(", restart %g, sure %g, lift %g, a tie: %s, seed: %s, ooda %d, multitier %d, combine %d",
               fw->restart, fw->sure, fw->lift, T[fw->tie],
               fw->seed_session ? "session" : "observation", fw->ooda_rounds, fw->multi_tier, fw->combine_clauses);
    }
    if (fw->nonly_predicate) { printf(", only the heads"); for (int i = 0; i < fw->nonly_predicate; i++) printf(" %s", fw->only_predicate[i]); }
    if (fw->nrefuse_witness) { printf(", refuses what is witnessed by"); for (int i = 0; i < fw->nrefuse_witness; i++) printf(" %s", fw->refuse_witness[i]); }
    printf("\n");
}
