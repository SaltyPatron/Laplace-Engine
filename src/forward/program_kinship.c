/* CILI-grounded compositional kinship & relation graph reasoning.
 * Zero hardcoded language strings: all kinship concepts and their algebraic
 * {U=parent, D=child, S=spouse} words come from firmware declarations
 * (`kinship CILI WORD GENDER CANONICAL`) and UD features (`possessive_feature`,
 * `agreement`). Output concepts are lexicalized back into the prompt's language
 * via `st->lexical.sense` and attested usage standings (`matches`). */
#include "program_frames_internal.h"
#include "program_endpoints.h"
#include <unicode/uchar.h>

/* A lexical form is a constituent, never a rewritten identity. A quoted
 * boundary only nominates a particle. The UD claims must authorize it. */
typedef struct {
    lp_id base, candidate, particle, variant;
    int end, genitive, affix, case_link, article, auxiliary;
    uint8_t possessive, gender;
} KinForm;

static int next_scalar(const FrameWord *w,size_t *pos,uint32_t *cp){
    if (w->bytes) return lp_utf8_next(w->bytes,w->len,pos,cp);
    if (*pos >= (w->nscalars ? w->nscalars : 1)) return 0;
    int64_t code=lp_tier0_codepoint(T0,w->nscalars ? w->scalars+*pos : &w->id);
    (*pos)++;
    if (code<0) return 0;
    *cp=(uint32_t)code;
    return 1;
}

static int property(uint32_t cp,const char *key,const char *name){
    const lp_layout *flags=lp_flags_map(NULL);
    const lp_field *field=flags ? lp_flags_field(flags,key) : NULL;
    if (!field) return 0;
    uint32_t value=lp_flags_get(flags,cp,field);
    if (!name) return value!=0;
    int32_t wanted=lp_flags_value(flags,field,name);
    return wanted>=0 && value==(uint32_t)wanted;
}

static int word_is_capitalized(const FrameWord *w){
    size_t p=0;
    uint32_t cp;
    return w->composed && next_scalar(w,&p,&cp) &&
        (property(cp,"Uppercase",NULL) || property(cp,"General_Category","Lt"));
}

static int token_is_comma(const FrameWord *w){
    int64_t cp=lp_tier0_codepoint(T0,&w->id);
    return cp>=0 && property((uint32_t)cp,"Word_Break","MidNum");
}

static int token_is_hyphen(const FrameWord *w){
    int64_t cp=lp_tier0_codepoint(T0,&w->id);
    return cp>=0 && property((uint32_t)cp,"Dash",NULL);
}

static KinForm *kinship_forms(Evidence *e,int total){
    const Firmware *fw=e->st->fw;
    const lp_tier0_record *aux=lp_highway_at(e->hw,e->upos->list,LP_UPOS_SLOT_AUX);
    const lp_tier0_record *part=lp_highway_at(e->hw,e->upos->list,LP_UPOS_SLOT_PART);
    KinForm *forms=lp_zalloc((size_t)total*sizeof *forms);
    Ids scalars={0},variants={0};
    for (int i=0;i<total;i++){
        const FrameWord *w=e->words+i;
        KinForm *f=forms+i;
        f->base=f->candidate=f->variant=w->id;
        f->end=i;
        if (!w->composed) continue;
        size_t p=0,split=0;
        uint32_t cp;
        scalars.n=variants.n=0;
        while (next_scalar(w,&p,&cp)){
            lp_id id;
            if (scalars.n && property(cp,"Quotation_Mark",NULL)) split=scalars.n;
            lp_id_codepoint(cp,&id); lp_push(&scalars,id);
            lp_id_codepoint((uint32_t)u_tolower((UChar32)cp),&id); lp_push(&variants,id);
        }
        if (!scalars.n) continue;
        if (split){
            lp_id_compose(scalars.v,split,&f->candidate);
            lp_id_compose(scalars.v+split,scalars.n-split,&f->particle);
        } else if (i+1<total && e->words[i+1].message==w->message && e->words[i+1].sentence==w->sentence){
            int64_t mark=lp_tier0_codepoint(T0,&e->words[i+1].id);
            if (mark>=0 && property((uint32_t)mark,"Quotation_Mark",NULL)){
                f->particle=e->words[++f->end].id;
                if (i+2<total && e->words[i+2].message==w->message &&
                    e->words[i+2].sentence==w->sentence && e->words[i+2].composed){
                    f->particle=pair_id(f->particle,e->words[++f->end].id);
                }
            }
        }
        lp_id_compose(variants.v,split?split:variants.n,&f->variant);
    }
    lp_vec_free(&scalars); lp_vec_free(&variants);
    enum { GEN, POSS, DEP, CASE, PARTICLE, ADPOSITION, ARTICLE, AUX, MASC, FEM, WIDTH };
    lp_id *tests=lp_zalloc((size_t)total*WIDTH*sizeof *tests);
    double *conf=lp_zalloc((size_t)total*WIDTH*sizeof *conf);
    for (int i=0;i<total;i++){
        const FrameWord *w=e->words+i;
        KinForm *f=forms+i;
        if (!w->composed) continue;
        lp_id *t=tests+(size_t)i*WIDTH;
        if (possible(e,i,LP_UPOS_SLOT_PRON) || possible(e,i,LP_UPOS_SLOT_DET)){
            if (!missing(fw->kinship_gender_id[0])) t[MASC]=pair_id(w->id,fw->kinship_gender_id[0]);
            if (!missing(fw->kinship_gender_id[1])) t[FEM]=pair_id(w->id,fw->kinship_gender_id[1]);
        }
        /* Competing annotations must refer to the same exact form.
         * An article on a case variant cannot defeat a possessive here. */
        if (!missing(fw->article_feature_id)) t[ARTICLE]=pair_id(w->id,fw->article_feature_id);
        if (aux && possible(e,i,LP_UPOS_SLOT_AUX)) t[AUX]=pair_id(f->variant,aux->id);
        if (!missing(fw->genitive_feature_id)) t[GEN]=pair_id(w->id,fw->genitive_feature_id);
        if (!missing(fw->possessive_feature_id)) t[POSS]=pair_id(w->id,fw->possessive_feature_id);
        if (!missing(f->particle)){
            if (part) t[PARTICLE]=pair_id(f->particle,part->id);
            if (allowed(e,e->schema[FB_CASE])) t[CASE]=triple_id(f->particle,e->schema[FB_CASE],f->candidate);
        }
        int j=f->end+1;
        while (j<total && !e->words[j].composed) j++;
        if (j>=total || w->message!=e->words[j].message || w->sentence!=e->words[j].sentence) continue;
        if (!missing(fw->genitive_relation_id) && allowed(e,fw->genitive_relation_id))
            t[DEP]=triple_id(f->candidate,fw->genitive_relation_id,forms[j].candidate);
        if (possible(e,i,LP_UPOS_SLOT_ADP) && allowed(e,e->schema[FB_CASE]))
            t[ADPOSITION]=triple_id(w->id,e->schema[FB_CASE],forms[j].candidate);
    }
    /* Do not probe a placeholder for absent features or repeated tokens. */
    lp_idmap *unique=lp_idmap_sized(sizeof(double));
    size_t count=(size_t)total*WIDTH;
    for (size_t i=0;i<count;i++) if (!missing(tests[i])) lp_idmap_put(unique,tests+i,NULL);
    for (size_t at=0;at<lp_idmap_count(unique) && room(e);){
        size_t n=lp_idmap_count(unique)-at;
        if (n>DB_ID_WINDOW) n=DB_ID_WINDOW;
        probe_conf(e,lp_idmap_keys(unique)+at,(int)n,conf);
        for (size_t i=0;i<n;i++) *(double *)lp_idmap_at(unique,at+i)=conf[i];
        at+=n;
    }
    for (int i=0;i<total;i++){
        KinForm *f=forms+i;
        double c[WIDTH]={0};
        for (int j=0;j<WIDTH;j++){
            double *v=lp_idmap_lookup(unique,tests+(size_t)i*WIDTH+j);
            if (v) c[j]=*v;
        }
        f->case_link=c[ADPOSITION]>0;
        f->article=c[ARTICLE]>0 && c[ARTICLE]>c[POSS];
        f->auxiliary=c[AUX]>0;
        if (possible(e,i,LP_UPOS_SLOT_PRON) || possible(e,i,LP_UPOS_SLOT_DET)){
            f->possessive=c[POSS]>c[ARTICLE] && !tag(e,i,LP_UPOS_SLOT_NOUN) &&
                !tag(e,i,LP_UPOS_SLOT_PROPN) && !tag(e,i,LP_UPOS_SLOT_VERB);
            f->gender=c[MASC]>c[FEM] ? 1 : c[FEM]>c[MASC] ? 2 : 0;
        }
        f->genitive=c[GEN]>0 || c[POSS]>0 || c[DEP]>0 || c[CASE]>0 || c[PARTICLE]>0;
        if (f->genitive){
            f->base=f->candidate;
            for (int j=i+1;j<=f->end;j++) forms[j].affix=1;
        } else if (!missing(f->particle)){
            f->variant=f->base;
            f->end=i;
        }
    }
    lp_idmap_free(unique); lp_free(tests); lp_free(conf);
    return forms;
}

static int is_function_word_tag(const Evidence *e, int i){
    return tag(e, i, LP_UPOS_SLOT_DET) || tag(e, i, LP_UPOS_SLOT_PRON) ||
           tag(e, i, LP_UPOS_SLOT_ADP) || tag(e, i, LP_UPOS_SLOT_AUX) ||
           tag(e, i, LP_UPOS_SLOT_CCONJ) || tag(e, i, LP_UPOS_SLOT_SCONJ) ||
           tag(e, i, LP_UPOS_SLOT_ADV) || tag(e, i, LP_UPOS_SLOT_INTJ) ||
           tag(e, i, LP_UPOS_SLOT_PUNCT) || tag(e, i, LP_UPOS_SLOT_PART);
}

/* Invert a kinship monoid word over {U, D, S}: reverse and swap U <-> D. */
static void monoid_invert(const char *src, char *dst, size_t cap){
    size_t n = strlen(src);
    if (n + 1 > cap) n = cap - 1;
    for (size_t i = 0; i < n; i++) {
        char ch = src[n - 1 - i];
        dst[i] = (ch == 'U') ? 'D' : (ch == 'D' ? 'U' : ch);
    }
    dst[n] = 0;
}

/* Reduce a free-monoid kinship path over {U, D, S} to canonical normal form:
 *   SS -> ""    (spouse's spouse = self)
 *   SD -> D     (spouse's child = child)
 *   US -> U     (parent's spouse = parent)
 *   DU -> ""    (child's parent = self/spouse along the bloodline)
 *   UDS -> SUD  (canonicalize sibling-in-law)
 */
static void monoid_reduce(char *w){
    int changed = 1;
    while (changed) {
        changed = 0;
        size_t n = strlen(w);
        for (size_t i = 0; i + 1 < n; i++) {
            if ((w[i] == 'S' && w[i + 1] == 'S') || (w[i] == 'D' && w[i + 1] == 'U')) {
                memmove(w + i, w + i + 2, n - i - 1);
                changed = 1; break;
            }
            if (w[i] == 'S' && w[i + 1] == 'D') {
                memmove(w + i, w + i + 1, n - i);
                changed = 1; break;
            }
            if (w[i] == 'U' && w[i + 1] == 'S') {
                memmove(w + i + 1, w + i + 2, n - i - 1);
                changed = 1; break;
            }
        }
        if (!changed && !strcmp(w, "UDS")) { strcpy(w, "SUD"); changed = 1; }
    }
}

typedef struct {
    lp_id id;
    int first_occ;
    int gender;        /* 0=unk, 1=M, 2=F */
    int gender_strong; /* 1 if explicitly attested by a gendered kinship role */
} KinPerson;

typedef struct {
    int u, v;
    char word[12];
} KinEdge;

static int find_or_add_person(KinPerson *ppl, int *np, int cap,
                              lp_id name,int occ){
    for (int i=0;i<*np;i++) if (eq(ppl[i].id,name)) return i;
    if (*np >= cap) return -1;
    int id = (*np)++;
    ppl[id] = (KinPerson){ .id = name, .first_occ = occ, .gender = 0, .gender_strong = 0 };
    return id;
}

static int add_anon_node(KinPerson *ppl, int *np, int cap){
    if (*np >= cap) return -1;
    int id = (*np)++;
    ppl[id] = (KinPerson){ .first_occ = -1, .gender = 0, .gender_strong = 0 };
    return id;
}

static void set_gender(KinPerson *p, int g, int strong){
    if (!p || g == 0) return;
    if (strong || !p->gender_strong) {
        p->gender = g;
        if (strong) p->gender_strong = 1;
    }
}

static void add_kin_edge(KinEdge *edges, int *ne, int cap, int u, int v, const char *word){
    if (u < 0 || v < 0 || u == v || !word || !*word) return;
    for (int i = 0; i < *ne; i++)
        if (edges[i].u == u && edges[i].v == v && !strcmp(edges[i].word, word)) return;
    if (*ne < cap) {
        edges[*ne].u = u; edges[*ne].v = v;
        strncpy(edges[*ne].word, word, sizeof(edges[*ne].word) - 1);
        edges[*ne].word[sizeof(edges[*ne].word) - 1] = 0;
        (*ne)++;
    }
    char inv[12]; monoid_invert(word, inv, sizeof inv);
    for (int i = 0; i < *ne; i++)
        if (edges[i].u == v && edges[i].v == u && !strcmp(edges[i].word, inv)) return;
    if (*ne < cap) {
        edges[*ne].u = v; edges[*ne].v = u;
        strncpy(edges[*ne].word, inv, sizeof(edges[*ne].word) - 1);
        edges[*ne].word[sizeof(edges[*ne].word) - 1] = 0;
        (*ne)++;
    }
}

/* A language can attest the same word for a neutral concept and either
 * gendered concept. Resolve that ambiguity with agreement on the lexical
 * form itself. Reuse the same witnessed readings for output selection. */
typedef struct { AttestedReading reading; double agreement; } KinName;

static int preferred_name(KinName a,KinName b){
    if (a.reading.usage!=b.reading.usage) return a.reading.usage>b.reading.usage;
    if (a.agreement!=b.agreement) return a.agreement>b.agreement;
    if (a.reading.confidence!=b.reading.confidence) return a.reading.confidence>b.reading.confidence;
    return memcmp(a.reading.proof.b,b.reading.proof.b,sizeof a.reading.proof.b)<0;
}

static lp_idmap *kinship_vocabulary(Evidence *e,KinName *names){
    const Firmware *fw=e->st->fw;
    lp_id *concepts=lp_alloc((size_t)fw->nkinship*sizeof *concepts);
    for (int j=0;j<fw->nkinship;j++) concepts[j]=fw->kinship[j].concept_id;
    AttestedReadings readings=read_attested_readings(e->st,concepts,fw->nkinship);
    lp_free(concepts);
    lp_idmap *by_word=lp_idmap_sized(sizeof(KinName));
    lp_idmap *tests=lp_idmap_new();
    for (size_t r=0;r<readings.n;r++){
        for (int g=0;g<2;g++){
            if (missing(fw->kinship_gender_id[g])) continue;
            lp_id claim=pair_id(readings.v[r].row.word,fw->kinship_gender_id[g]);
            lp_idmap_put(tests,&claim,NULL);
        }
    }
    double *confidence=lp_idmap_count(tests) ? lp_zalloc(lp_idmap_count(tests)*sizeof *confidence) : NULL;
    for (size_t at=0;at<lp_idmap_count(tests) && room(e);){
        size_t n=lp_idmap_count(tests)-at;
        if (n>DB_ID_WINDOW) n=DB_ID_WINDOW;
        probe_conf(e,lp_idmap_keys(tests)+at,(int)n,confidence+at);
        at+=n;
    }
    for (size_t r=0;r<readings.n;r++){
        const AttestedReading *lx=readings.v+r;
        int j=lx->row.src;
        if (j<0 || j>=fw->nkinship) continue;
        KinName value={.reading=*lx};
        int gender=fw->kinship[j].gender;
        if (gender){
            for (int g=0;g<2;g++){
                lp_id claim=pair_id(lx->row.word,fw->kinship_gender_id[g]);
                int64_t k=lp_idmap_find(tests,&claim);
                if (k>=0) value.agreement+=(g+1==gender ? 1 : -1)*confidence[k];
            }
        }
        bool fresh=false;
        KinName *slot=lp_idmap_get(by_word,&lx->row.word,&fresh);
        if (fresh || fw->kinship[j].canonical>fw->kinship[slot->reading.row.src].canonical ||
            (fw->kinship[j].canonical==fw->kinship[slot->reading.row.src].canonical &&
             preferred_name(value,*slot))) *slot=value;
        if (!names[j].reading.confidence || preferred_name(value,names[j])) names[j]=value;
    }
    if (e->st->trace_out)
        fprintf(e->st->trace_out,"LEXICAL    languages=%d kinship readings=%zu\n",e->st->nlang,readings.n);
    lp_idmap_free(tests);
    lp_free(confidence);
    lp_vec_free(&readings);
    return by_word;
}

int lp_pf_try_kinship_graph(Evidence *e, int total, int focus,
                            lp_id *out_word_id, double *out_conf, int *out_ambig){
    const Firmware *fw = e->st->fw;
    *out_word_id = (lp_id){{0}};
    *out_conf = 0.0;
    *out_ambig = 0;
    if (!fw || !fw->nkinship || !e->st->pg || !e->st->rd || !e->st->lexical.np ||
        missing(e->st->lexical.sense) || total <= 4 || focus < 0) return 0;

    /* Locate the question clause boundary from the UD interrogative focus
     * rather than assuming the last sentence has a preceding period (many real
     * stories omit a period before "How is X related to Y?"). Step back over
     * one immediately preceding ADP if attached to focus (e.g. "To whom"). */
    int qstart = focus;
    for (int j = focus - 1; j >= 0 && e->words[j].sentence == e->words[focus].sentence; j--) {
        if (!e->words[j].composed) continue;
        if (possible(e, j, LP_UPOS_SLOT_ADP) && !tag(e, j, LP_UPOS_SLOT_NOUN) && !tag(e, j, LP_UPOS_SLOT_PROPN))
            qstart = j;
        break;
    }
    if (qstart <= 2) return 0;

    /* Quick syntactic gate on question sentence BEFORE any DB probes:
     * must contain two distinct capitalized named entities (Q_B before ADP,
     * Q_A after ADP), e.g., "How is Michael related to Clarence?". */
    int q_adp = -1, qb_occ = -1, qa_occ = -1;
    for (int i = qstart; i < total; i++) {
        if (!e->words[i].composed || i == focus) continue;
        if (q_adp < 0 && i > qstart && possible(e, i, LP_UPOS_SLOT_ADP) &&
            !word_is_capitalized(&e->words[i]) && !tag(e, i, LP_UPOS_SLOT_PROPN) &&
            !tag(e, i, LP_UPOS_SLOT_DET) && !tag(e, i, LP_UPOS_SLOT_AUX) && qb_occ >= 0) {
            q_adp = i;
            continue;
        }
        if (word_is_capitalized(&e->words[i]) && !is_function_word_tag(e, i) && i > qstart) {
            if (q_adp < 0 && qb_occ < 0) qb_occ = i;
            else if (q_adp >= 0 && qa_occ < 0) qa_occ = i;
        }
    }
    if (qb_occ < 0 || qa_occ < 0 || q_adp < 0) return 0;

    if (!e->st->nlang) lp_program_resolve_lang_witnesses(e->st, true);
    if (!e->st->nlang) return 0;
    KinForm *forms=kinship_forms(e,total);
    lp_id qb_name=forms[qb_occ].base,qa_name=forms[qa_occ].base;
    if (eq(qb_name,qa_name)) { lp_free(forms); return 0; }

    /* 1. Read the firmware concepts once and expand unmatched inflections via UD. */
    int *kin_at = lp_alloc((size_t)qstart * sizeof *kin_at);
    int *kin_end = lp_alloc((size_t)qstart * sizeof *kin_end);
    for (int i = 0; i < qstart; i++) { kin_at[i] = -1; kin_end[i] = i; }
    KinName names[sizeof fw->kinship / sizeof fw->kinship[0]]={0};
    lp_idmap *word_to_kin=kinship_vocabulary(e,names);

    lp_id *tok_low = lp_zalloc((size_t)qstart * sizeof *tok_low);
    lp_idmap *unmatched_nouns = lp_idmap_new();
    for (int i = 0; i < qstart; i++) {
        if (!e->words[i].composed || is_function_word_tag(e, i) || !lp_pf_premise_word_allowed(e, i)) continue;
        if (forms[i].affix) continue;
        /* Preserve ordered punctuation and constituent identities. */
        if (i+4<qstart && e->words[i+4].message==e->words[i].message &&
            e->words[i+4].sentence==e->words[i].sentence &&
            token_is_hyphen(&e->words[i+1]) && e->words[i+2].composed &&
            token_is_hyphen(&e->words[i+3]) && e->words[i+4].composed){
            lp_id parts[5]={forms[i].variant,e->words[i+1].id,forms[i+2].variant,
                            e->words[i+3].id,forms[i+4].variant},compound;
            lp_id_compose(parts,5,&compound);
            KinName *hit=lp_idmap_lookup(word_to_kin,&compound);
            if (hit){ kin_at[i]=hit->reading.row.src; kin_end[i]=i+4; continue; }
        }
        lp_id lid=forms[i].variant;
        tok_low[i] = lid;
        KinName *hit = lp_idmap_lookup(word_to_kin, &lid);
        if (hit) { kin_at[i] = hit->reading.row.src; kin_end[i] = i; continue; }
        /* Also check exact-case form for languages with capitalized nouns (e.g. German). */
        hit = lp_idmap_lookup(word_to_kin, &forms[i].base);
        if (hit) { kin_at[i] = hit->reading.row.src; kin_end[i] = i; continue; }
        /* Queue unmatched non-function, non-verb, non-adj tokens for plural/inflected
         * UD lemma expansion (including mid-sentence capitalized plurals like "Grandsons"). */
        if (!tag(e, i, LP_UPOS_SLOT_VERB) && !tag(e, i, LP_UPOS_SLOT_ADJ))
            lp_idmap_put(unmatched_nouns, &lid, NULL);
    }

    if (!missing(e->schema[FB_LEMMA]) && lp_idmap_count(unmatched_nouns) > 0 && room(e)) {
        Strands klms = {0};
        collect(e, unmatched_nouns, &e->schema[FB_LEMMA], &klms);
        for (int i = 0; i < qstart; i++) {
            if (kin_at[i] >= 0 || missing(tok_low[i])) continue;
            double best_lc = -1.0; int best_k = -1;
            for (size_t k = 0; k < klms.n; k++) {
                if (!eq(klms.v[k].a, tok_low[i])) continue;
                KinName *hit = lp_idmap_lookup(word_to_kin, &klms.v[k].b);
                if (hit && klms.v[k].confidence > best_lc) {
                    best_lc = klms.v[k].confidence;
                    best_k = hit->reading.row.src;
                }
            }
            if (best_k >= 0) { kin_at[i] = best_k; kin_end[i] = i; }
        }
        lp_vec_free(&klms);
    }
    lp_idmap_free(unmatched_nouns);
    lp_idmap_free(word_to_kin);
    lp_free(tok_low);

    int any_kin = 0;
    for (int i = 0; i < qstart; i++) if (kin_at[i] >= 0) { any_kin = 1; break; }
    if (e->st->trace_out){
        fprintf(e->st->trace_out,"KINSHIP    support=%d; languages",any_kin);
        for (int i=0;i<e->st->nlang;i++){
            char hex[33]; lp_id_hex(e->st->lang+i,hex);
            fprintf(e->st->trace_out," %s",hex);
        }
        fputc('\n',e->st->trace_out);
    }
    if (!any_kin) { lp_free(forms); lp_free(kin_at); lp_free(kin_end); return 0; }

    /* 2. Agreement features were read together with the genitive claims. */
    lp_id f_masc=fw->kinship_gender_id[0],f_fem=fw->kinship_gender_id[1];

    /* 3. Identify all named participants across the passage. Always seed Q_A, Q_B. */
    KinPerson ppl[128]; int nppl = 0;
    int qa_id = find_or_add_person(ppl, &nppl, 128, qa_name, qa_occ);
    int qb_id = find_or_add_person(ppl, &nppl, 128, qb_name, qb_occ);

    /* First pass: collect mid-sentence capitalized non-kinship proper names. */
    int *person_at = lp_alloc((size_t)qstart * sizeof *person_at);
    uint8_t *person_gen = lp_zalloc((size_t)qstart);
    for (int i = 0; i < qstart; i++) person_at[i] = -1;

    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < qstart; i++) {
            if (!e->words[i].composed || kin_at[i] >= 0) continue;
            if (!word_is_capitalized(&e->words[i])) continue;
            if (forms[i].affix || !lp_pf_premise_word_allowed(e,i)) continue;
            int cg=forms[i].genitive;
            int known=0;
            for (int p=0;p<nppl && !known;p++) if (eq(ppl[p].id,forms[i].base)) known=1;
            if (!known && (forms[i].article || is_function_word_tag(e,i))) continue;
            int sent_start = (i == 0 || e->words[i].sentence != e->words[i - 1].sentence);
            /* Also check if previous tokens in same sentence were only punctuation/space. */
            if (!sent_start) {
                int any_prev = 0;
                for (int j = i - 1; j >= 0 && e->words[j].sentence == e->words[i].sentence; j--)
                    if (e->words[j].composed) { any_prev = 1; break; }
                if (!any_prev) sent_start = 1;
            }
            if (pass == 0 && sent_start) continue;
            if (pass == 1 && !sent_start) continue;
            if (pass == 1) {
                /* Sentence-initial word: accept if already known as a name, attested PROPN
                 * (not VERB/ADJ), genitive-marked ("Belva's"), or unattested exact-form OOV
                 * capitalized proper name (missing role/mask, or exact_df == 0 even if its
                 * lowercased spelling collides with a foreign common noun like Italian "belva"). */
                int exact_oov = (e->st && e->st->df_ready && e->st->df_exact &&
                                 i < e->st->nocc && e->st->df_exact[i] == 0);
                int oov_name = exact_oov || (missing(e->words[i].role) && !(e->words[i].mask & lp_mask_field(e->upos)));
                if (!known && !cg && !oov_name &&
                    !(possible(e, i, LP_UPOS_SLOT_PROPN) && !tag(e, i, LP_UPOS_SLOT_VERB) && !tag(e, i, LP_UPOS_SLOT_ADJ)))
                    continue;
            }
            int pid = find_or_add_person(ppl, &nppl, 128, forms[i].base, i);
            if (pid >= 0) {
                person_at[i] = pid;
                person_gen[i] = (uint8_t)cg;
            }
        }
    }

    /* 4. Extract directed kinship edges sentence by sentence. */
    KinEdge edges[256]; int nedges = 0;
    /* Track pending unnamed kinship mention from previous sentence for "Her/His name is Y". */
    int prev_sent_ppl[16], prev_sent_is_obj[16], nprev_ppl = 0;
    int pending_owner = -1, pending_kin = -1, pending_sent = -1;

    for (int s_lo = 0; s_lo < qstart; ) {
        size_t cur_sent = e->words[s_lo].sentence;
        int s_hi = s_lo;
        while (s_hi < qstart && e->words[s_hi].sentence == cur_sent) s_hi++;

        /* Split fused missing-period sentences inside [s_lo..s_hi-1]: when a
         * capitalized person (not preceded by comma/CCONJ/SCONJ/ADP/VERB/AUX/DET/POSS)
         * immediately follows a lowercase non-kinship noun or a genitive-owned
         * capitalized place noun ("mall Michael", "House Harold's", "class Harold"),
         * break the clause right before that person. */
        for (int split = s_lo + 2; split < s_hi; split++) {
            if (person_at[split] < 0) continue;
            int prev_c = -1, has_comma = 0;
            for (int j = split - 1; j >= s_lo; j--) {
                if (token_is_comma(&e->words[j])) { has_comma = 1; break; }
                if (e->words[j].composed) { prev_c = j; break; }
            }
            if (has_comma || prev_c < s_lo) continue;
            /* Also split exact consecutive repeated person name ("Tony Tony", "Nicolas Nicolas"). */
            if (person_at[prev_c] == person_at[split]) {
                s_hi = split;
                break;
            }
            if (kin_at[prev_c] >= 0 || person_at[prev_c] >= 0 || forms[prev_c].possessive ||
                forms[prev_c].case_link || forms[prev_c].auxiliary ||
                is_function_word_tag(e, prev_c) || tag(e, prev_c, LP_UPOS_SLOT_VERB)) continue;
            if (!word_is_capitalized(&e->words[prev_c]) || person_gen[split]) {
                s_hi = split;
                break;
            }
        }

        /* Check if this sentence is a naming continuation for a pending kinship
         * mention in the previous sentence: "[POSS/DET/K] [NOUN] cop Y"
         * (e.g. "Her name is Emily.", "The Grandsons name is Tony"). */
        if (pending_owner >= 0 && pending_kin >= 0 && (int)cur_sent <= pending_sent + 1) {
            int cop = -1, named_p = -1, has_poss_or_k = 0, poss_g = 0;
            for (int i = s_lo; i < s_hi; i++) {
                if (!e->words[i].composed) continue;
                if (cop < 0 && possible(e, i, LP_UPOS_SLOT_AUX)) { cop = i; continue; }
                if (cop < 0) {
                    if (forms[i].possessive) { has_poss_or_k = 1; poss_g = forms[i].gender; }
                    else if (kin_at[i] >= 0 && !strcmp(fw->kinship[kin_at[i]].word, fw->kinship[pending_kin].word)) has_poss_or_k = 1;
                } else if (person_at[i] >= 0 && named_p < 0) {
                    named_p = person_at[i];
                }
            }
            if (cop >= 0 && named_p >= 0 && has_poss_or_k) {
                int kg = fw->kinship[pending_kin].gender;
                if (kg == 0 || poss_g == 0 || kg == poss_g) {
                    add_kin_edge(edges, &nedges, 256, pending_owner, named_p, fw->kinship[pending_kin].word);
                    set_gender(&ppl[named_p], kg ? kg : poss_g, 1);
                    pending_owner = -1; pending_kin = -1;
                }
            }
        }

        int cur_ppl[16], cur_ppl_is_obj[16], ncur_ppl = 0;
        int last_poss_owner = -1, last_poss_g = 0;
        int last_gen_owner = -1;
        /* Track per-kinship owner in this sentence for chained genitives ("his son's daughter"). */
        int kin_anon_target[64], kin_tok_pos[64], nkin_seen = 0;

        /* Pre-scan reciprocal plural sibling pattern: "P1 CCONJ P2 cop siblings" or
         * "P1 CCONJ P2 ... their mother/father" (shared parent => siblings). */
        {
            int p1 = -1, p2 = -1, saw_cc = 0;
            for (int i = s_lo; i < s_hi; i++) {
                if (!e->words[i].composed) continue;
                if (person_at[i] >= 0) {
                    if (p1 < 0) p1 = person_at[i];
                    else if (saw_cc && p2 < 0) { p2 = person_at[i]; break; }
                    else break;
                } else if (p1 >= 0 && !saw_cc && tag(e, i, LP_UPOS_SLOT_CCONJ)) saw_cc = 1;
                else if (p1 >= 0) break;
            }
            if (p1 >= 0 && p2 >= 0 && p1 != p2) {
                for (int i = s_lo; i < s_hi; i++) {
                    if (kin_at[i] < 0) continue;
                    const char *kw = fw->kinship[kin_at[i]].word;
                    if (!strcmp(kw, "UD") && fw->kinship[kin_at[i]].gender == 0) {
                        add_kin_edge(edges, &nedges, 256, p1, p2, "UD");
                    } else if (!strcmp(kw, "U")) {
                        /* Check if preceded by neutral possessive ("their mother/parents"). */
                        for (int j = i - 1; j >= s_lo && j >= i - 4; j--) {
                            if (forms[j].possessive && forms[j].gender == 0) {
                                add_kin_edge(edges, &nedges, 256, p1, p2, "UD");
                                break;
                            }
                        }
                    }
                }
            }
        }

        for (int i = s_lo; i < s_hi; i++) {
            if (person_at[i] >= 0) {
                int pid = person_at[i];
                if (ncur_ppl < 16) {
                    /* Mark whether this person was introduced as a genitive modifier
                     * ("Clarence's granddaughter, Emily") or as a kinship appositive object
                     * ("his father Robert") rather than a primary clause subject. */
                    int is_obj = person_gen[i] ? 1 : 0;
                    if (!is_obj) {
                        for (int j = i - 1; j >= s_lo && j >= i - 3; j--) {
                            if (token_is_comma(&e->words[j]) || !e->words[j].composed) continue;
                            if (kin_at[j] >= 0) {
                                /* If preceded by a possessive ("his father Robert"), Robert is an object;
                                 * if preceded by a genitive ("Clarence's granddaughter, Emily"), Emily is the subject! */
                                for (int t = j - 1; t >= s_lo && t >= j - 3; t--) {
                                    if (forms[t].possessive) { is_obj = 1; break; }
                                    if (person_at[t] >= 0) break;
                                }
                            }
                            break;
                        }
                    }
                    cur_ppl[ncur_ppl] = pid;
                    cur_ppl_is_obj[ncur_ppl] = is_obj;
                    ncur_ppl++;
                }
            }
            if (kin_at[i] < 0) continue;
            /* Skip if another kinship noun immediately follows as head (e.g. "Baby brother"). */
            {
                int next_c = -1;
                for (int j = kin_end[i] + 1; j < s_hi; j++) {
                    if (e->words[j].composed) { next_c = j; break; }
                    if (token_is_comma(&e->words[j])) break;
                }
                if (next_c >= 0 && kin_at[next_c] >= 0 && !person_gen[i]) continue;
            }

            int kidx = kin_at[i];
            int kend = kin_end[i];
            const char *kword = fw->kinship[kidx].word;
            int kgender = fw->kinship[kidx].gender;

            /* Check if this kinship noun itself carries genitive ('s) before another kinship noun
             * (e.g. "his son's daughter", "her mother's husband"). */
            int k_has_gen=forms[kend].genitive,k_gen_end=forms[kend].end;
            int chained_to_next_kin = 0;
            if (k_has_gen) {
                for (int j = k_gen_end + 1; j < s_hi && j <= k_gen_end + 4; j++) {
                    if (e->words[j].composed) {
                        if (kin_at[j] >= 0) chained_to_next_kin = 1;
                        break;
                    }
                }
            }

            /* --- A. Locate owner(s) to the left of kinship word i --- */
            int owners[2] = { -1, -1 }, nowners = 0;
            int left_phrase_start = i;
            int owner_from_poss = 0;
            int skipped_mods = 0;
            for (int j = i - 1; j >= s_lo && skipped_mods <= 4; j--) {
                if (forms[j].affix || !e->words[j].composed) {
                    if (token_is_comma(&e->words[j])) break;
                    continue;
                }
                /* Case A1a: Chained previous kinship genitive ("son's daughter"). */
                if (kin_at[j] >= 0) {
                    for (int ks = nkin_seen - 1; ks >= 0; ks--) {
                        if (kin_tok_pos[ks] == j && kin_anon_target[ks] >= 0) {
                            owners[nowners++] = kin_anon_target[ks];
                            left_phrase_start = j;
                            break;
                        }
                    }
                    if (nowners) break;
                }
                /* Case A1b: Person genitive ("Clarence's granddaughter", "Joshua 'son"). */
                if (person_at[j] >= 0) {
                    /* Also allow bare appositive "Y, X brother" (no verb between X and K). */
                    if (person_gen[j] || (skipped_mods == 0 && j > s_lo)) {
                        owners[nowners++] = person_at[j];
                        left_phrase_start = j;
                        break;
                    }
                }
                /* Case A2: Possessive pronoun ("his son", "her brother", "their son"). */
                if (forms[j].possessive) {
                    int pg = forms[j].gender;
                    left_phrase_start = j;
                    owner_from_poss = 1;
                    if (pg == 0) {
                        /* Plural neutral possessive ("their"): attach to up to 2 most recent people in sentence. */
                        for (int p = ncur_ppl - 1; p >= 0 && nowners < 2; p--) {
                            int dup = 0;
                            for (int q = 0; q < nowners; q++) if (owners[q] == cur_ppl[p]) dup = 1;
                            if (!dup) owners[nowners++] = cur_ppl[p];
                        }
                    } else {
                        /* Gendered possessive ("his"/"her"):
                         * 1. If immediately coordinated after a prior same-gender possessive
                         *    ("Ronald invited his father Robert and his brother James"),
                         *    keep the same clause owner.
                         * 2. Otherwise prefer a non-object clause subject in this sentence
                         *    whose gender matches (or is unknown), then any matching person
                         *    in this sentence, then the previous sentence. */
                        int chosen = -1;
                        if (last_poss_owner >= 0 && last_poss_g == pg) {
                            /* Check if CCONJ appears between previous person and j without a new main verb. */
                            int saw_cc = 0, saw_v = 0;
                            for (int t = j - 1; t >= s_lo && t >= j - 6; t--) {
                                if (!e->words[t].composed) continue;
                                if (tag(e, t, LP_UPOS_SLOT_CCONJ)) { saw_cc = 1; break; }
                                if (tag(e, t, LP_UPOS_SLOT_VERB)) { saw_v = 1; break; }
                            }
                            if (saw_cc && !saw_v) chosen = last_poss_owner;
                        }
                        if (chosen < 0) {
                            int subj_match = -1, subj_unk = -1, any_match = -1, any_unk = -1;
                            for (int p = ncur_ppl - 1; p >= 0; p--) {
                                int pid = cur_ppl[p];
                                if (ppl[pid].gender == pg) {
                                    if (any_match < 0) any_match = pid;
                                    if (!cur_ppl_is_obj[p] && subj_match < 0) subj_match = pid;
                                } else if (ppl[pid].gender == 0) {
                                    if (any_unk < 0) any_unk = pid;
                                    if (!cur_ppl_is_obj[p] && subj_unk < 0) subj_unk = pid;
                                }
                            }
                            if (subj_match >= 0) chosen = subj_match;
                            else if (any_match >= 0) chosen = any_match;
                            else if (subj_unk >= 0) chosen = subj_unk;
                            else chosen = any_unk;
                        }
                        if (chosen < 0) {
                            /* Across a sentence boundary (Centering Theory):
                             * - If an earlier non-possessive subject pronoun of matching
                             *   gender opened this sentence ("So he asked his daughter..."),
                             *   the possessive continues the previous sentence's SUBJECT.
                             * - If the possessive opens the sentence directly ("Her brother
                             *   Wallace..."), it binds the most recently introduced matching
                             *   referent from the previous sentence. */
                            int has_subj_pron = 0;
                            for (int t = s_lo; t < j && !has_subj_pron; t++) {
                                if (e->words[t].composed && forms[t].gender == pg &&
                                    possible(e, t, LP_UPOS_SLOT_PRON)) {
                                    for (int v = t + 1; v < j; v++) {
                                        if (e->words[v].composed &&
                                            (tag(e, v, LP_UPOS_SLOT_VERB) || tag(e, v, LP_UPOS_SLOT_AUX))) {
                                            has_subj_pron = 1;
                                            break;
                                        }
                                    }
                                }
                            }
                            if (has_subj_pron) {
                                int subj_match = -1, any_match = -1, subj_unk = -1, any_unk = -1;
                                for (int p = nprev_ppl - 1; p >= 0; p--) {
                                    int pid = prev_sent_ppl[p];
                                    if (ppl[pid].gender == pg) {
                                        if (any_match < 0) any_match = pid;
                                        if (!prev_sent_is_obj[p] && subj_match < 0) subj_match = pid;
                                    } else if (ppl[pid].gender == 0) {
                                        if (any_unk < 0) any_unk = pid;
                                        if (!prev_sent_is_obj[p] && subj_unk < 0) subj_unk = pid;
                                    }
                                }
                                if (subj_match >= 0) chosen = subj_match;
                                else if (any_match >= 0) chosen = any_match;
                                else if (subj_unk >= 0) chosen = subj_unk;
                                else chosen = any_unk;
                            } else {
                                for (int p = nprev_ppl - 1; p >= 0; p--) {
                                    int pid = prev_sent_ppl[p];
                                    if (ppl[pid].gender == pg) { chosen = pid; break; }
                                    if (ppl[pid].gender == 0 && chosen < 0) chosen = pid;
                                }
                            }
                        }
                        if (chosen >= 0) {
                            owners[nowners++] = chosen;
                            set_gender(&ppl[chosen], pg, 0);
                            last_poss_owner = chosen;
                            last_poss_g = pg;
                        }
                    }
                    break;
                }
                /* Coordinated genitive/possessive head ("Bernardo's father, Antonio,
                 * and grandfather, Harold"): inherit the active clause's prior genitive owner. */
                if (tag(e, j, LP_UPOS_SLOT_CCONJ) && last_gen_owner >= 0 && skipped_mods <= 2) {
                    owners[nowners++] = last_gen_owner;
                    left_phrase_start = j;
                    break;
                }
                /* Respect the same copula boundary as the target scan below.
                 * A name can have genitive testimony in another context. That
                 * does not make the subject beyond this copula an owner. */
                if (tag(e, j, LP_UPOS_SLOT_VERB) || forms[j].auxiliary || possible(e, j, LP_UPOS_SLOT_AUX) ||
                    tag(e, j, LP_UPOS_SLOT_ADP) || tag(e, j, LP_UPOS_SLOT_CCONJ) ||
                    tag(e, j, LP_UPOS_SLOT_SCONJ)) break;
                skipped_mods++;
            }
            if (nowners == 1 && !owner_from_poss) last_gen_owner = owners[0];

            int owner_after=-1;
            /* Case A3: Prepositional "Y cop [DET] K of X". */
            int target = -1;
            if (!nowners) {
                int saw_adp = -1;
                for (int j = kend + 1; j < s_hi && j <= kend + 4; j++) {
                    if (!e->words[j].composed) continue;
                    if (saw_adp < 0 && (forms[j].case_link || (possible(e, j, LP_UPOS_SLOT_ADP) && !tag(e, j, LP_UPOS_SLOT_NOUN)))) {
                        saw_adp = j; continue;
                    }
                    if (saw_adp >= 0 && person_at[j] >= 0) {
                        owner_after=j;
                        owners[nowners++] = person_at[j];
                        break;
                    }
                    if (saw_adp >= 0) break;
                }
            }

            /* --- B. Locate target Y --- */
            if (chained_to_next_kin) {
                target = add_anon_node(ppl, &nppl, 128);
                if (target >= 0 && nkin_seen < 64) {
                    kin_tok_pos[nkin_seen] = i;
                    kin_anon_target[nkin_seen++] = target;
                }
            }
            /* B1: Immediately following person ("granddaughter, Emily", "brother Glen's",
             *     "son, Joshua", or naming participle "daughter named Earline"). */
            int target_from_named = 0;
            if (target < 0) {
                int commas = 0, words_after = 0;
                for (int j = (owner_after>=0 ? owner_after : k_has_gen ? k_gen_end : kend) + 1; j < s_hi && words_after <= 2; j++) {
                    if (token_is_comma(&e->words[j])) { if (++commas > 1) break; continue; }
                    if (!e->words[j].composed) continue;
                    if (person_at[j] >= 0) { target = person_at[j]; break; }
                    /* Allow "was/is Y", one participle ("named/called Y"), or a single intervening lowercase noun if genitive. */
                    if (possible(e, j, LP_UPOS_SLOT_AUX)) { words_after++; continue; }
                    if (!k_has_gen && words_after == 0 && possible(e, j, LP_UPOS_SLOT_VERB) && !word_is_capitalized(&e->words[j])) {
                        words_after++; target_from_named = 1; continue;
                    }
                    if (k_has_gen && words_after == 0 && tag(e, j, LP_UPOS_SLOT_NOUN) && !word_is_capitalized(&e->words[j])) { words_after++; continue; }
                    break;
                }
            }
            /* Case A4: Possession-of-kin with explicit named target ("Alice had a daughter named Earline"). */
            if (!nowners && target >= 0 && target_from_named && ncur_ppl > 0) {
                int subj = -1;
                for (int p = ncur_ppl - 1; p >= 0; p--) {
                    if (cur_ppl[p] == target) continue;
                    if (!cur_ppl_is_obj[p]) { subj = cur_ppl[p]; break; }
                    if (subj < 0) subj = cur_ppl[p];
                }
                if (subj >= 0) owners[nowners++] = subj;
            }
            /* B2: Preceding "Y cop [owner's/poss] [mod*] K" or "Y , owner's K"
             *     ("Glen is Emily's brand new Baby brother", "Natasha, Francisco's daughter"). */
            if (target < 0) {
                int saw_cop_or_comma = 0;
                for (int j = left_phrase_start - 1; j >= s_lo && j >= left_phrase_start - 8; j--) {
                    if (token_is_comma(&e->words[j])) { saw_cop_or_comma = 1; continue; }
                    if (!e->words[j].composed) continue;
                    if (person_at[j]<0 && (possible(e, j, LP_UPOS_SLOT_AUX) || forms[j].article || tag(e, j, LP_UPOS_SLOT_DET))) {
                        if (possible(e, j, LP_UPOS_SLOT_AUX)) saw_cop_or_comma = 1;
                        continue;
                    }
                    if (person_at[j] >= 0 && saw_cop_or_comma) {
                        int cand = person_at[j];
                        int is_owner = 0;
                        for (int o = 0; o < nowners; o++) if (owners[o] == cand) is_owner = 1;
                        if (!is_owner) target = cand;
                    }
                    break;
                }
            }

            if (e->st->trace_out)
                fprintf(e->st->trace_out,"KINSHIP    occurrence=%d role=%s owners=%d first=%d post=%d target=%d\n",
                        i,kword,nowners,owners[0],owner_after,target);
            if (nowners > 0 && target >= 0) {
                for (int o = 0; o < nowners; o++)
                    add_kin_edge(edges, &nedges, 256, owners[o], target, kword);
                set_gender(&ppl[target], kgender, 1);
            } else if (nowners == 1 && target < 0) {
                /* Save for next-sentence naming ("Her name is Emily."). */
                pending_owner = owners[0];
                pending_kin = kidx;
                pending_sent = (int)cur_sent;
            } else if (nowners == 0 && target < 0 && ncur_ppl == 1 && !owner_from_poss) {
                /* E.g. "Clarence has 3 children, and one grandson. The Grandsons name is Tony" */
                pending_owner = cur_ppl[0];
                pending_kin = kidx;
                pending_sent = (int)cur_sent;
            }
        }

        if (ncur_ppl > 0) {
            nprev_ppl = ncur_ppl;
            memcpy(prev_sent_ppl, cur_ppl, (size_t)ncur_ppl * sizeof(int));
            memcpy(prev_sent_is_obj, cur_ppl_is_obj, (size_t)ncur_ppl * sizeof(int));
        }
        s_lo = s_hi;
    }

    lp_free(person_gen); lp_free(person_at);
    lp_free(forms); lp_free(kin_end); lp_free(kin_at);

    if (nedges == 0) return 0;

    /* 5. BFS from Q_A to Q_B over the kinship graph to collect shortest simple
     *    path(s), reduce via {U, D, S} monoid rules, and verify uniqueness. */
    typedef struct { int node, prev_node, depth; char last_edge[12]; char word[64]; uint64_t vis_lo, vis_hi; } BfsNode;
    BfsNode *q = lp_alloc(1024 * sizeof *q);
    int qh = 0, qt = 0;
    BfsNode start = { .node = qa_id, .prev_node = -1, .depth = 0, .last_edge = "", .word = "", .vis_lo = 0, .vis_hi = 0 };
    if (qa_id < 64) start.vis_lo |= (1ull << qa_id); else start.vis_hi |= (1ull << (qa_id - 64));
    q[qt++] = start;

    int best_depth = 999;
    char best_word[32] = "";
    int found = 0, conflict = 0;

    while (qh < qt && !conflict) {
        BfsNode cur = q[qh++];
        if (cur.depth > best_depth || cur.depth >= 10) continue;
        if (cur.node == qb_id && cur.depth > 0) {
            char red[64];
            strncpy(red, cur.word, sizeof(red) - 1); red[sizeof(red) - 1] = 0;
            monoid_reduce(red);
            if (!*red) strcpy(red, "S"); /* DU -> spouse between distinct people */
            if (!found) {
                found = 1; best_depth = cur.depth;
                strncpy(best_word, red, sizeof(best_word) - 1);
                best_word[sizeof(best_word) - 1] = 0;
            } else if (strcmp(best_word, red) != 0) {
                conflict = 1;
            }
            continue;
        }
        for (int i = 0; i < nedges; i++) {
            if (edges[i].u != cur.node) continue;
            int nxt = edges[i].v;
            int seen = (nxt < 64) ? ((cur.vis_lo >> nxt) & 1) : ((cur.vis_hi >> (nxt - 64)) & 1);
            if (seen) continue;
            /* Contradiction guard on inferred single-hop co-parent step
             * (u --["D"]--> child --["U"]--> v): block if u and v share an attested
             * binary gender, OR if u already has an explicit spouse or another
             * distinct co-parent (monogamous kinship contradiction). */
            if (cur.prev_node >= 0 && !strcmp(cur.last_edge, "D") && !strcmp(edges[i].word, "U")) {
                int u = cur.prev_node;
                if (ppl[u].gender != 0 && ppl[nxt].gender != 0 && ppl[u].gender == ppl[nxt].gender)
                    continue;
                int has_other_partner = 0;
                for (int j = 0; j < nedges && !has_other_partner; j++) {
                    if (edges[j].u == u && !strcmp(edges[j].word, "S") && edges[j].v != nxt)
                        has_other_partner = 1;
                    else if (edges[j].u == u && !strcmp(edges[j].word, "D")) {
                        int child_j = edges[j].v;
                        for (int k = 0; k < nedges; k++) {
                            if (edges[k].u == child_j && !strcmp(edges[k].word, "U") &&
                                edges[k].v != u && edges[k].v != nxt) {
                                has_other_partner = 1;
                                break;
                            }
                        }
                    }
                }
                if (has_other_partner) continue;
            }
            if (qt >= 1024) break;
            BfsNode nb = cur;
            nb.prev_node = cur.node;
            nb.node = nxt;
            nb.depth = cur.depth + 1;
            size_t el = strlen(edges[i].word);
            strncpy(nb.last_edge, edges[i].word, sizeof(nb.last_edge) - 1);
            nb.last_edge[sizeof(nb.last_edge) - 1] = 0;
            if (nxt < 64) nb.vis_lo |= (1ull << nxt); else nb.vis_hi |= (1ull << (nxt - 64));
            size_t cl = strlen(nb.word);
            if (cl + el + 1 >= sizeof nb.word) continue;
            memcpy(nb.word + cl, edges[i].word, el + 1);
            monoid_reduce(nb.word);
            q[qt++] = nb;
        }
    }
    lp_free(q);

    if (e->st->trace_out) {
        fprintf(e->st->trace_out,"KINSHIP    %d people, %d directed edges, Q(%d -> %d) found=%d conflict=%d word=%s tgt_g=%d\n",
                nppl,nedges,qa_id,qb_id,found,conflict,best_word,ppl[qb_id].gender);
        for (int i=0;i<nedges;i+=2)
            fprintf(e->st->trace_out,"           edge: %d --[%s]--> %d\n",edges[i].u,edges[i].word,edges[i].v);
    }

    if (conflict) { *out_ambig = 1; return 0; }
    if (!found) return 0;

    /* 6. Map reduced monoid word + target Q_B's gender to canonical firmware CILI concept.
     *    If target Q_B's gender was never stated in-story, check attested UD Gender=Masc/Fem
     *    on Q_B's name as a secondary fallback (never overriding in-story evidence). */
    int target_g = ppl[qb_id].gender;
    if (target_g == 0 && (!missing(f_masc) || !missing(f_fem)) && room(e)) {
        lp_id qbid = qb_name;
        lp_id gtests[2] = {
            !missing(f_masc) ? pair_id(qbid, f_masc) : (lp_id){{0}},
            !missing(f_fem)  ? pair_id(qbid, f_fem)  : (lp_id){{0}}
        };
        double gconf[2] = { 0.0, 0.0 };
        probe_conf(e, gtests, 2, gconf);
        if (gconf[0] > gconf[1] + 1e-6 && gconf[0] > 0.0) target_g = 1;
        else if (gconf[1] > gconf[0] + 1e-6 && gconf[1] > 0.0) target_g = 2;
    }
    int match_k = -1;
    for (int j = 0; j < fw->nkinship; j++) {
        if (!fw->kinship[j].canonical) continue;
        if (strcmp(fw->kinship[j].word, best_word) != 0) continue;
        if (fw->kinship[j].gender == target_g) { match_k = j; break; }
    }
    if (match_k < 0 && target_g != 0) {
        /* Gender-neutral relations like "cousin" (UUDD U) match any target gender. */
        for (int j = 0; j < fw->nkinship; j++) {
            if (!fw->kinship[j].canonical) continue;
            if (strcmp(fw->kinship[j].word, best_word) == 0 && fw->kinship[j].gender == 0) {
                match_k = j; break;
            }
        }
    }
    if (match_k < 0) return 0;

    /* 7. Lexicalize the CILI concept into the prompt's language via substrate standings. */
    AttestedReading name=names[match_k].reading;
    if (e->exhausted || !(name.confidence>0.0)) return 0;
    *out_word_id=name.row.word;
    *out_conf=name.confidence;
    remember_annotation(e,name.proof,&name.rating);
    return 1;
}
