#!/usr/bin/env python3
"""Source notation, open identifiers and scoped argument slots, read without a database.

Their committed readback runs against the deployed database in tests/deployed/semantic-interpretation.py."""
import argparse
import csv
import gzip
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument('engine', type=Path)
    parser.add_argument('--recipes', type=Path,
                        help='Verify the selected installed recipe resources instead of checkout resources')
    args = parser.parse_args()
    engine = args.engine.resolve()
    installed_recipes = args.recipes.resolve() if args.recipes else Path(__file__).resolve().parents[1] / 'recipes'
    with tempfile.TemporaryDirectory(prefix='semantic-interpretation-', dir=os.environ.get('TMPDIR')) as scratch:
        root = Path(scratch)
        recipes = root / 'recipes'
        # Runtime recipes refer to already compiled grammars. Grammar source
        # trees belong to preparation/build and are not per-check payloads.
        shutil.copytree(installed_recipes, recipes, ignore=shutil.ignore_patterns('grammars'))
        shutil.copytree(installed_recipes.parent / 'firmware', root / 'firmware')
        source = recipes / 'semantic-alignment'
        source.mkdir()
        (source / 'source').write_text(
            'name semantic-alignment\nwitness Source vocabulary alignment\nclass AcademicCurated\n'
            'root $LAPLACE_DATA/alignment\n', encoding='utf-8')
        data = root / 'data/alignment'
        data.mkdir(parents=True)
        for spelling, how, vocabulary, pos in [('letters', 'crosswalk', 'wordnet-pos', 'n'),
                                                ('names', 'vocabulary', 'english-pos', 'noun'),
                                                ('canonical', None, None, 'NOUN')]:
            (source / f'{spelling}.recipe').write_text(
                f'name align-{spelling}\nmatch {spelling}.tsv\n'
                'tier row by \\n\nnames word pos pointer from to\ntier field by \\t\n'
                'thing row word\ncontent word from to\n'
                'type pos upos' + (f' {how} {vocabulary}' if vocabulary else '') + '\n'
                'type pointer pbroleset node\nvalue upos pos\nvalue pbroleset pointer\n'
                'attest row pos pointer\nmaps row from pbroleset to to vnclass\n', encoding='utf-8')
            (data / f'{spelling}.tsv').write_text(
                f'duck\t{pos}\tlaplace-unlisted.987654321\tduck.03\tnovel-987654321.2\n', encoding='utf-8')
        with (data / 'letters.tsv').open('a', encoding='utf-8') as file:
            file.write('duck\tv\tlaplace-unlisted.987654321\tduck.03\tnovel-987654321.2\n')
        propbank = root / 'data/propbank'
        propbank.mkdir()
        (recipes / 'propbank/source').write_text(
            'name propbank\nwitness Scoped predicate arguments\nclass AcademicCurated\n'
            'root $LAPLACE_DATA/propbank\n', encoding='utf-8')
        (propbank / 'duck.xml').write_text('''<frameset><predicate lemma="duck">
<roleset id="duck.01" name="avoid"><aliases><alias pos="v">duck</alias></aliases>
<roles><role n="0" f="PAG" descr="avoider"><rolelinks><rolelink resource="FrameNet" class="leave-51.2">Mover</rolelink></rolelinks></role></roles>
<example name="first"><text>PersonX ducks.</text><propbank><arg type="ARG0">PersonX</arg></propbank></example></roleset>
<roleset id="duck.02" name="bird"><aliases><alias pos="n">duck</alias></aliases>
<roles><role n="0" f="PPT" descr="bird"/></roles>
<example name="second"><text>PersonX ducks.</text><propbank><arg type="ARG0">PersonX</arg><arg type="ARG1">PersonY</arg></propbank></example></roleset>
</predicate></frameset>''', encoding='utf-8')
        env = dict(os.environ, LAPLACE_RECIPES=str(recipes), LAPLACE_DATA=str(root / 'data'),
                   LAPLACE_WORK=str(root / 'work'), LAPLACE_INGEST_ONE='1', LAPLACE_INGEST_JOURNAL='off')

        def run(*arguments, expected=0, extra=None):
            result = subprocess.run([str(engine), *map(str, arguments)], env=dict(env, **(extra or {})),
                                    capture_output=True, text=True, encoding='utf-8', errors='replace', timeout=180)
            output = result.stdout + result.stderr
            assert result.returncode == expected, (arguments, result.returncode, output)
            return output

        # TSV emitted by binary decoders escapes the byte itself. In
        # particular, an even run of backslashes leaves a real separator.
        # Compare every column so a shift cannot hide behind a row count.
        escaped = root / 'test-escaped.tsv'
        labels = ('toxicity', 'severe_toxicity', 'obscene', 'threat', 'insult',
                  'identity_attack', 'sexual_explicit')
        scores = ('0', '0.1', '0.2', '0.3', '0.4', '0.5', '0.6')
        cells = [(b'a\\\\', r'a\\'), (b'b\\\tfoo', r'b\tfoo'), (b'c\\\nbar', r'c\nbar'),
                 (b'd\\\\\\\\', r'd\\\\'), (b'e\\\\n', r'e\\n'), (b'f\\\rbar', r'f\rbar')]
        escaped.write_bytes(('\t'.join(('text', *labels)) + '\n').encode() + b''.join(
            raw + b'\t' + '\t'.join(scores).encode() + b'\n' for raw, _ in cells))
        expected_fields = sorted((subject, 'sexually_explicit' if name == 'sexual_explicit' else name, score)
                                 for _, subject in cells for name, score in zip(labels, scores))
        def checked_annotations(output, expected, assessments):
            # TSV exposes the immediate children of a scored text handle.
            # Rejoin only those children and account for every emitted claim.
            facts, rated = [], []
            for line in output.splitlines():
                if not line.startswith('claim\t'):
                    continue
                _, _, score, *parts = line.split('\t')
                if tuple(parts) in expected:
                    assert float(score) == 1, line
                    facts.append(tuple(parts))
                else:
                    rated.append((''.join(parts), float(score)))
            assert sorted(rated) == sorted(assessments), (rated, assessments)
            return sorted(facts)

        for workers in (1, 4):
            output = run('ingest', '--claims-tsv', '-j', workers, '-s', 'civil-comments', escaped)
            actual = checked_annotations(output, expected_fields, [(subject, 1) for _, subject in cells])
            assert actual == expected_fields, (workers, actual, expected_fields)
        print('PASS escaped text, record boundaries and all subsequent score columns')

        # A trailing subject applies to the entire declaration. Losing
        # it silently transfers the readings to the record's default subject.
        fields = [f'column{i}' for i in range(97)]
        (source / 'wide.recipe').write_text(
            'name wide-annotations\nmatch wide.tsv\ntier row by \\n\nheader\ntier field by \\t\n'
            'thing row item\ncontent item observer column*\nrelation "reading" column*\n'
            'attest row ' + ' '.join(fields) + ' of observer\n', encoding='utf8')
        wide = data / 'wide.tsv'
        wide.write_text('item\tobserver\t' + '\t'.join(fields) + '\n'
                        'item-A\treader-B\t' + '\t'.join(str(i) for i in range(len(fields))) + '\n',
                        encoding='utf8')
        for workers in (1, 4):
            output = run('ingest', '--claims-tsv', '-j', workers, '-s', 'semantic-alignment', wide)
            actual = sorted(tuple(line.split('\t')[3:]) for line in output.splitlines() if line.startswith('claim\t'))
            assert actual == sorted(('reader-B', 'reading', str(i)) for i in range(len(fields))), actual
        wide.unlink()
        print('PASS all wide record fields retain the trailing subject')

        (source / 'voters.recipe').write_text(
            'name multi-voter\nmatch voters.tsv\ntier row by \\n\nnames item grade json\ntier field by \\t\n'
            'part json grammar json\nthing row item\ncontent item grade contributor\n'
            'relation "judgment" grade\nattest row grade with json/sources/sources/contributor\n', encoding='utf8')
        voters = data / 'voters.tsv'
        ids = [f'observer-{i:03d}' for i in range(97)]
        for order in (ids, ids[::-1]):
            voters.write_text('item-A\tpositive\t' + json.dumps({
                'sources': [{'contributor': who} for who in order]}) + '\n', encoding='utf8')
            prior = None
            for workers in (1, 4):
                output = run('ingest', '--claims-tsv', '-j', workers, '-s', 'semantic-alignment', voters)
                actual = [line.split('\t')[3:] for line in output.splitlines() if line.startswith('claim\t')]
                assert actual == [['item-A', 'judgment', 'positive']] * len(order), len(actual)
                records = [line for line in output.splitlines() if line.startswith('record\t')]
                assert records and (prior is None or prior == records), records
                prior = records
                display = ''.join(records)
                positions = [display.index(who) for who in order]
                assert positions == sorted(positions), positions
        voters.unlink()
        print('PASS all nested contributors preserve source order and worker-invariant record identities')

        dependencies=root/'omw-dependencies.xml'
        dependencies.write_text('<LexicalResource>' + ''.join(
            f'<Lexicon id="wordnet-{version}" label="Wordnet {version}" language="en" email="owner@example.test" '
            f'license="wordnet" version="1.0"><Requires ref="omw-en" version="{version}"/>'
            f'<LexicalEntry id="word-{version}"><Lemma writtenForm="example" partOfSpeech="n"/></LexicalEntry></Lexicon>'
            for version in ('2.0','3.0')) + '</LexicalResource>',encoding='utf8')
        for workers in (1,4):
            text=run('ingest','--claims-tsv','-j',workers,'-s','open-multilingual-wordnet',dependencies)
            claims=[tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            assert sorted(claims)==sorted([
                ('Wordnet 2.0','requires wordnet','[omw-en, 2.0]'),
                ('Wordnet 3.0','requires wordnet','[omw-en, 3.0]'),
                *[('example','NOUN')]*2]),(workers,claims,text)
        print('PASS WN-LMF dependencies retain both the required resource and its version')

        tatoeba = root / 'data/tatoeba'
        tatoeba.mkdir()
        tatoeba_source = recipes / 'tatoeba/source'
        tatoeba_source.write_text('name tatoeba\nwitness Tatoeba\nclass UserCuratedResource\n'
            'root $LAPLACE_DATA/tatoeba\nprefer sentences_detailed.csv over sentences.csv\n'
            'prefer sentences.csv over sentences_CC0.csv\n', encoding='utf-8')
        plain_sentences = '1\teng\tPreferred cat.\n2\teng\tFallback dog.\n'
        rich_sentences = ''.join(line+'\t\\N\t2026-01-01\t2026-01-01\n'
            for line in plain_sentences.splitlines()) + '3\teng\tOnly detailed.\t\\N\t2026-01-01\t2026-01-01\n'
        (tatoeba / 'links.csv').write_text('1\t2\n', encoding='utf-8')
        for available in ('both', 'detailed', 'plain', 'cc0', 'all', 'detailed_cc0', 'plain_cc0', 'directory'):
            plain = tatoeba / 'sentences.csv'
            detailed = tatoeba / 'sentences_detailed.csv'
            cc0 = tatoeba / 'sentences_CC0.csv'
            if plain.exists(): plain.unlink()
            if cc0.exists(): cc0.unlink()
            if detailed.is_dir(): detailed.rmdir()
            elif detailed.exists(): detailed.unlink()
            if available not in ('detailed', 'detailed_cc0', 'cc0'): plain.write_text(plain_sentences, encoding='utf-8')
            if available in ('both', 'detailed', 'all', 'detailed_cc0'): detailed.write_text(rich_sentences, encoding='utf-8')
            elif available == 'directory': detailed.mkdir()
            if available in ('cc0', 'all', 'detailed_cc0', 'plain_cc0'): cc0.write_text(''.join(line+'\t2026-01-01\n' for line in plain_sentences.splitlines()), encoding='utf-8')
            readings = []
            for workers in (1, 4):
                text = run('ingest', '--claims-tsv', '-j', workers, '-s', 'tatoeba', tatoeba)
                claims = [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
                languages = [claim for claim in claims if len(claim)==3 and claim[1]=='language']
                expected_languages = [(word, 'language', 'eng') for word in
                    (['Preferred cat.', 'Fallback dog.', 'Only detailed.'] if available in ('both','detailed','all','detailed_cc0')
                     else ['Preferred cat.', 'Fallback dog.'])]
                assert sorted(languages)==sorted(expected_languages), (available, claims, text)
                assert claims.count(('Fallback dog.', 'translation', 'Preferred cat.'))==1, claims
                assert 'unresolved obligations: 0 ' in text, text
                readings.append(claims)
            assert readings[0]==readings[1], (available, readings)
        preferred_source = tatoeba_source.read_text(encoding='utf-8')
        tatoeba_source.write_text(preferred_source+'prefer sentences.csv over sentences_detailed.csv\n', encoding='utf-8')
        rejected = run('ingest', '--catalog', expected=2)
        assert 'cyclic source file preference' in rejected, rejected
        tatoeba_source.write_text(preferred_source, encoding='utf-8')
        print('PASS preferred sentence export avoids duplicate readings; links resolve with either provider and directories do not hide the fallback')
        (tatoeba / 'links.csv').write_text('1\t2\n1\t999\n999\t2\n999\t998\n', encoding='utf-8')
        for workers in (1,4):
            progress = root / f'tatoeba-domain-{workers}.jsonl'
            text = run('ingest','--claims-tsv','-j',workers,'-s','tatoeba',tatoeba,
                extra={'LAPLACE_INGEST_PROGRESS_PATH':str(progress),'LAPLACE_RECORD_WINDOW_BYTES':'1'})
            claims = [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            assert claims.count(('Fallback dog.','translation','Preferred cat.'))==1, claims
            assert 'declared reference-domain exclusions: 3 records' in text, text
            assert 'unresolved obligations: 0 ' in text, text
            frames = [json.loads(line) for line in progress.read_text(encoding='utf-8').splitlines()]
            links_done = [frame for frame in frames if frame['event']=='file-composed' and frame['file'].endswith('links.csv')]
            assert len(links_done)==1 and links_done[0]['records']==4, ('Framed rows read, including exclusions, were not reported',frames)
        link_recipe = recipes / 'tatoeba/links.recipe'
        admitted_recipe = link_recipe.read_text(encoding='utf-8')
        link_recipe.write_text('\n'.join(line for line in admitted_recipe.splitlines()
            if not line.startswith('admit references '))+'\n',encoding='utf-8')
        strict = run('ingest','--claims-tsv','-s','tatoeba',tatoeba,expected=1)
        assert 'unresolved identifier references' in strict, strict
        link_recipe.write_text(admitted_recipe,encoding='utf-8')
        (tatoeba / 'links.csv').write_text('1\t2\n',encoding='utf-8')
        print('PASS explicit exported reference domains count exclusions and preserve strict references elsewhere')

        dictionary = root / 'data/Wiktionary'
        dictionary.mkdir()
        dictionary_file = dictionary / 'kaikki.org-dictionary-fixture.jsonl'
        dictionary_entries = [
            {'lang_code':'en','word':'animal','pos':'noun','original_title':'Unsupported titles/animal',
             'hyponyms':[{'word':'domestic','tags':['domestic'],'raw_tags':['regional label'],
                          'qualifier':'chiefly rural','urls':['https://en.wiktionary.org/wiki/domestic']}],
             'instances':[{'word':'Spot'}],
             'forms':[{'form':'animals','head_nr':1}],
             'senses':[{'glosses':['living organism'],'compound_of':[{'word':'anima'}],
                        'examples':[{'text':'wild animal','literal_meaning':'breathing thing'}]}]},
            {'lang_code':'en','word':'move','pos':'verb','troponyms':[{'word':'run'}]},
            {'lang_code':'en','word':'colour','pos':'noun','redirects':['color']}]
        dictionary_text = ''.join(json.dumps(entry)+'\n' for entry in dictionary_entries)
        dictionary_file.write_text(dictionary_text,encoding='utf-8')
        readings=[]
        for workers in (1,4):
            text=run('ingest','--claims-tsv','-j',workers,'-s','wiktionary-kaikki',dictionary)
            claims=[tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            for expected in [('[animal, language:eng, NOUN]','hyponym','domestic'),
                             ('[animal, language:eng, NOUN]','has instance','Spot'),
                             ('[move, language:eng, VERB]','troponym','run'),
                             ('domestic','qualifier','domestic'),
                             ('domestic','unparsed qualifier','regional label'),
                             ('domestic','unparsed qualifier','chiefly rural'),
                             ('living organism','compound of','anima'),
                             ('wild animal','literal meaning','breathing thing'),
                             ('[colour, language:eng, NOUN]','redirects to','color')]:
                assert claims.count(expected)==1,(expected,claims,text)
            assert 'unresolved obligations: 0 ' in text,text
            readings.append(claims)
        assert readings[0]==readings[1],readings
        dictionary_entries[0]['unmapped_head_pointer']=1
        dictionary_file.write_text(''.join(json.dumps(entry)+'\n' for entry in dictionary_entries),encoding='utf-8')
        rejected=run('ingest','--claims-tsv','-s','wiktionary-kaikki',dictionary,expected=1)
        assert 'attest unmapped_head_pointer' in rejected,rejected
        dictionary_file.write_text(dictionary_text,encoding='utf-8')
        print('PASS dictionary linkage direction, lexical relations, omitted template/URL pointers, and explicit fail-closed rejection on undeclared keys')


        sentence = root / 'spacing.conllu'
        conllu = ('# text = {text}\n# text_en = Translated.\n'
            '1\tsee\tsee\tVERB\tVB\tNumber=Sing|Tense=Pres\t0\troot\t_\tCxnElt=1:Agent\n'
            '2\ta\ta\tNOUN\tNN\t_\t1\tobj\t_\tSpaceAfter=No|CxnElt=named:Patient\n'
            '3\t.\t.\tPUNCT\t.\tPunctType=Peri\t1\tpunct\t_\t_\n\n')
        for spacing in ('see a.', 'see  a.', 'see\u00a0a.'):
            sentence.write_text(conllu.format(text=spacing), encoding='utf-8')
            readings = []
            for workers in (1, 4):
                text = run('ingest', '--claims-tsv', '-j', workers, '-s', 'universal-dependencies', sentence)
                claims = [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
                assert (spacing, 'translation', 'Translated.') in claims, claims
                assert ('see', '[see, Agent]') in claims and ('a', '[named, Patient]') in claims, claims
                # FEATS must split via kv_pipe into individual [Key, Value] claims, never monolithic strings.
                assert ('see', '[Number, Sing]') in claims and ('see', '[Tense, Pres]') in claims, claims
                assert ('see', 'Number=Sing|Tense=Pres') not in claims, claims
                # Bare deprels must not double-attest unary [word, deprel] or duplicate root; PUNCT must not emit [., punct, verb] or self-XPOS.
                assert claims.count(('see', 'root')) == 1, claims
                assert ('a', 'obj') not in claims and ('a', 'obj', 'see') in claims, claims
                assert ('.', 'lemma', '.') in claims and ('.', '[PunctType, Peri]') in claims, claims
                assert ('.', 'PUNCT') in claims and ('.', 'punct', 'see') not in claims and ('.', 'part of speech', '.') not in claims, claims
                assert 'unresolved obligations: 0 ' in text and 'mismatched 0' in text, text
                readings.append(claims)
            assert readings[0] == readings[1], readings
        sentence.write_text(conllu.format(text='see b.'), encoding='utf-8')
        rejected = run('ingest', '--no-load', '-s', 'universal-dependencies', sentence, expected=2)
        assert sentence.as_posix() in rejected and 'at byte' in rejected and 'declared text differs' in rejected, rejected
        for annotation in ('__', 'GTtags=', '_|literal-marker'):
            sentence.write_text(conllu.format(text='see a.').replace('CxnElt=1:Agent', annotation), encoding='utf-8')
            accepted = run('ingest', '--no-load', '-s', 'universal-dependencies', sentence)
            assert 'unresolved obligations: 0 ' in accepted and 'mismatched 0' in accepted and 'does not parse completely' not in accepted, accepted
        sentence.write_text(conllu.format(text='see a.').replace('VERB\tVB\tNumber=Sing|Tense=Pres', 'VERB\t_\tBareFlag'), encoding='utf-8')
        rejected = run('ingest', '--no-load', '-s', 'universal-dependencies', sentence, expected=2)
        assert 'injected field FEATS' in rejected, rejected
        print('PASS original sentence spacing, numeric and literal construction anchors, MISC markers and strict FEATS')

        homograph = root / 'category-homograph.conllu'
        homograph.write_text('# text = go flat\n'
            '1\tgo\tgo\tVERB\t_\t_\t0\troot\t_\t_\n'
            '2\tflat\tflat\tX\t_\t_\t1\tflat:name\t_\t_\n\n', encoding='utf-8')
        for workers in (1, 4):
            text = run('ingest', '--claims-tsv', '-j', workers, '-s', 'universal-dependencies', homograph)
            claims = [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            assert ('flat', 'flat:name', 'go') in claims, claims
            assert ('flat', 'flat') not in claims and 'unresolved obligations: 0 ' in text, text
        self_source = recipes / 'self-values'
        self_source.mkdir()
        (self_source / 'source').write_text('name self-values\nwitness Self values\n'
            'class AcademicCurated\nroot $LAPLACE_DATA/self-values\n', encoding='utf-8')
        self_data = root / 'data/self-values'
        self_data.mkdir()
        for name, category in [('untyped', '-'), ('unknown', 'deprel')]:
            (self_source / f'{name}.recipe').write_text(f'name self-{name}\nmatch {name}.tsv\n'
                'tier row by \\n\nnames word category\ntier field by \\t\n'
                f'thing row word\ncontent word category\nvalue {category} category\nattest row category\n', encoding='utf-8')
            path = self_data / f'{name}.tsv'
            path.write_text('laplace-unlisted-self\tlaplace-unlisted-self\n', encoding='utf-8')
            text = run('ingest', '--no-load', '-s', 'self-values', path, expected=1)
            assert 'value equal to its thing' in text, text
        print('PASS known category homographs retain edges without repeated-run claims; unknown self-values remain blocked')

        annotations = root / 'treebank-annotations.conllu'
        annotation_text = ('# text = go home\n'
            '1\tgo\tgo\tVERB\t_\t_\t0\troot\t_\tFunctor=0:PRED|LUWPOS=verb|LUWBILabel=B|BunsetuPositionType=SEM_HEAD\n'
            '2\thome\thome\tNOUN\t_\t_\t1\tobl\t_\tFunctor=1:DIR3,2:LOC|CxnElt=1:Agent,named:Patient\n\n')
        annotations.write_text(annotation_text, encoding='utf-8')
        expected_annotations = [('go', 'functor', 'PRED'),
            ('home', 'functor', '[[go, DIR3], [home, LOC]]'),
            ('go', 'luw pos', 'verb'),
            ('go', 'luw boundary', 'B'),
            ('go', 'bunsetsu position', 'SEM_HEAD')]
        for workers in (1, 4):
            text = run('ingest', '--claims-tsv', '-j', workers, '-s', 'universal-dependencies', annotations)
            claims = [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            for claim in expected_annotations:
                assert claim in claims, (claim, claims)
            assert ('home', '[[go, Agent], [named, Patient]]') in claims, claims
            assert 'unresolved obligations: 0 ' in text, text
        annotations.write_text(annotation_text.replace('1:DIR3', '99:DIR3'), encoding='utf-8')
        rejected = run('ingest', '--no-load', '-s', 'universal-dependencies', annotations, expected=1)
        assert 'unresolved identifier references' in rejected, rejected
        print('PASS documented treebank annotations retain independent layers, root functors and resolved t-tree parents; dangling parents fail')

        # Existing record-local rows whose surface form is '_' (literal underscore SYM
        # or covert multiword subtoken) must not raise unknown-key errors when another
        # token's HEAD points to them, while genuinely dangling HEADs still fail.
        empty_head = root / 'empty-head.conllu'
        empty_head_text = ('# text = _ (\n'
            '1\t_\t_\tSYM\tSYM\t_\t0\troot\t0:root\t_\n'
            '2\t(\t(\tSYM\tSYM\t_\t1\tparataxis\t1:parataxis\t_\n\n')
        empty_head.write_text(empty_head_text, encoding='utf-8')
        text = run('ingest', '--claims-tsv', '-s', 'universal-dependencies', empty_head)
        claims = [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
        assert ('(', 'parataxis') in claims and 'unresolved obligations: 0 ' in text, (claims, text)
        empty_head.write_text(empty_head_text.replace('\t1\tparataxis\t1:parataxis', '\t99\tparataxis\t99:parataxis'), encoding='utf-8')
        rejected = run('ingest', '--no-load', '-s', 'universal-dependencies', empty_head, expected=1)
        assert 'unresolved identifier references' in rejected, rejected
        print('PASS existing empty-form CoNLL-U heads fall back cleanly without hiding dangling HEADs')

        # Concatenated multi-root WSD XML (e.g. semcor+omsti.data.xml) must ingest
        # all top-level <corpus> scopes cleanly when scope-multiroot is declared,
        # while ordinary single-root XML recipes still reject a second root element.
        wsd_multi = root / 'multi.data.xml'
        wsd_multi.write_text(
            '<?xml version="1.0" encoding="UTF-8" ?>\n'
            '<corpus lang="en" source="semcor">\n'
            '<text id="d0"><sentence id="d0.s0"><wf lemma="run" pos="VERB">runs</wf></sentence></text>\n'
            '</corpus>\n'
            '<corpus lang="en" source="mun">\n'
            '<text id="d1"><sentence id="d1.s0"><wf lemma="walk" pos="VERB">walks</wf></sentence></text>\n'
            '</corpus>\n', encoding='utf-8')
        text = run('ingest', '--claims-tsv', '-s', 'wsd-evaluation-framework', wsd_multi)
        claims = [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
        assert ('runs', 'lemma', 'run') in claims and ('walks', 'lemma', 'walk') in claims, claims
        assert 'unresolved obligations: 0 ' in text and 'mismatched 0' in text, text
        two_roots = root / 'ucd.all.flat.xml'
        two_roots.write_text(
            '<?xml version="1.0" encoding="UTF-8"?>\n'
            '<ucd xmlns="http://www.unicode.org/ns/2003/ucd/1.0"><blocks/></ucd>\n'
            '<ucd xmlns="http://www.unicode.org/ns/2003/ucd/1.0"><blocks/></ucd>\n', encoding='utf-8')
        rejected = run('ingest', '--no-load', '-s', 'unicode', two_roots, expected=2)
        assert 'invalid packaging scope' in rejected, rejected
        print('PASS multi-root WSD XML ingests all corpora while strict single-root XML still rejects a second root')

        pages = root / 'ud-pages'
        pages.mkdir()
        for feature,definition,value in [('Poss','possessive','it is possessive'),('Abbr','abbreviation','it is abbreviated')]:
            (pages / (feature+'.md')).write_text(
                f"---\ntitle: '{feature}'\nshortdef: '{definition}'\n---\n"
                f'### <a name="Yes">`Yes`</a>: {value}\n', encoding='utf-8')
        expected_pages=[('Poss','short definition','possessive'),('[Poss, Yes]','called','it is possessive'),
                        ('Abbr','short definition','abbreviation'),('[Abbr, Yes]','called','it is abbreviated')]
        for workers in (1,4):
            text=run('ingest','--claims-tsv','-j',workers,'-s','universal-dependencies-documentation',pages)
            claims=[tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            assert sorted(claims)==sorted(expected_pages),(workers,claims,text)
        missing=pages/'Red.md'
        missing.write_text('### <a name="Mo">`Mo`</a>: Monosylabic\n',encoding='utf-8')
        text=run('ingest','--claims-tsv','-s','universal-dependencies-documentation',missing)
        assert [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]==[
            ('[Red, Mo]','called','Monosylabic')],text
        print('PASS documented page relations retain feature-local values and the declared headerless filename subject')

        frame=root/'framenet-pattern.xml'
        meanings={'Target':'Target','WSL':'word status','Other':'special syntactic phenomena','Sent':'sentence annotation',
                  **dict.fromkeys(['Noun','Verb','Adj','Adv','Prep','Scon','Art'],'part-of-speech-specific annotation'),
                  **dict.fromkeys(['CEE','CE','CstrPT','GovX'],'construction annotation layer'),
                  'BNC':'part of speech','PENN':'part of speech','FE':'frame element','GF':'grammatical function',
                  'PT':'phrase type','NER':'Named Entity Recognition'}
        layers=''.join(f'<layer name="{name}" rank="1"><label start="{5 if name=="Target" else 0}" '
                       f'end="{7 if name=="Target" else 3}" name="{name if name=="Target" else "Marker"}"/></layer>'
                       for name in meanings)
        frame.write_text('<lexUnit frame="Abandonment" frameID="2031" name="abandon.v" ID="14839" POS="V">'
            '<lexeme name="abandon" POS="V"/><valences><FEGroupRealization>'
            '<pattern><valenceUnit FE="Agent" PT="NP" GF="Ext"/><valenceUnit FE="Action" PT="DNI" GF=""/></pattern>'
            '<pattern><valenceUnit FE="Agent" PT="NP" GF="Obj"/><valenceUnit FE="Action" PT="DNI" GF=""/></pattern>'
            '</FEGroupRealization></valences><subCorpus><sentence><text>They ran.</text>'
            '<annotationSet luID="14839">'+layers+
            '<layer name="FE" rank="2"><label itype="DNI" name="Agent"/>'
            '<label start="0" end="3" name="Person"/></layer>'
            '</annotationSet></sentence></subCorpus></lexUnit>', encoding='utf-8')
        lu='[Abandonment, abandon.v]'
        expected_frame=[
            (lu,'[abandon, VERB, _, _]'),(lu,'VERB'),(lu,'consist of','abandon'),
            ('['+lu+', valence pattern]','[AgentAction, NPDNI, Ext_]'),
            ('['+lu+', valence pattern]','[AgentAction, NPDNI, Obj_]'),
            (lu,'example','They ran.')]
        expected_frame += [('They ran.', meaning,
            '[[Abandonmentabandon.v, 5, 7], ['+name+', 1, ['+('5, 7, Target' if name=='Target' else '0, 3, Marker')+']]]')
            for name, meaning in meanings.items()]
        expected_frame.append(('They ran.', 'frame element',
            '[[Abandonmentabandon.v, 5, 7], [FE, 2, [DNI, Agent], [0, 3, Person]]]'))
        for workers in (1,4):
            text=run('ingest','--claims-tsv','-j',workers,'-s','framenet',frame)
            claims=[tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            assert sorted(claims)==sorted(expected_frame),(workers,claims,text)
            assert 'mismatched 0' in text,text
        # Equal values across distinct aligned layer slots (breakBefore="false"
        # and headword="false") must remain distinct from each other and from
        # absent slots ('_'), wrapped in a tuple payload rather than a predicate
        # slot (Laplace-Engine#197 / Laplace-postgres#61).
        dup_layers=root/'framenet-word-relations.xml'
        dup_layers.write_text('<frame ID="999" name="Word_relations">'
            '<lexUnit ID="7493" name="meronym.n" POS="N">'
            '<lexeme POS="N" breakBefore="false" headword="false" name="meronym"/>'
            '</lexUnit></frame>', encoding='utf-8')
        expected_dup=[
            ('Word_relations','lexical unit','[Word_relations, meronym.n]'),
            ('[Word_relations, meronym.n]','[meronym, NOUN, false, false]'),
            ('[Word_relations, meronym.n]','NOUN'),
            ('[Word_relations, meronym.n]','consist of','meronym'),
        ]
        for workers in (1,4):
            text=run('ingest','--claims-tsv','-j',workers,'-s','framenet',dup_layers)
            claims=[tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            assert sorted(claims)==sorted(expected_dup),(workers,claims,text)
            assert 'mismatched 0' in text,text
        print('PASS FrameNet valence, ordered layers, equal-valued aligned slots, target offsets, ranks and null instantiation')

        brown=root/'ca01'
        brown.write_text('\n\nCount/nn //in minute/nn ./.\nUse/vb and/or/cc !/.\n'
                         '/l//nn AAb//nn /r//nn ///nn Fulton/np-tl\n\n',encoding='utf-8')
        readings=[]
        for workers in (1,4):
            text=run('ingest','--claims-tsv','-j',workers,'-s','brown',brown)
            claims=[tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            # The tags reach UD's parts of speech through the highway's brown tagset crosswalk edges
            # without fabricating per-token synthetic denotes claims.
            assert len(claims)==12,(claims,text)
            assert ('/','ADP') in claims and ('and/or','CCONJ') in claims,claims
            assert ('!','PUNCT') in claims and ('Fulton','NOUN') in claims,claims
            assert all((word,'NOUN') in claims for word in ('/l/', 'AAb/', '/r/', '//')),claims
            assert not any(len(c)==3 and c[1]=='denotes' for c in claims),claims
            assert 'mismatched 0' in text,text
            readings.append(sorted(claims))
        assert readings[0]==readings[1],readings
        unknown=root/'cb01'
        unknown.write_text('\n\nCount/nn minute/zz\n\n',encoding='utf-8')
        text=run('ingest','--claims-tsv','-j',1,'-s','brown',unknown,expected=1)
        assert '[tag zz]' in text and 'semantic_omissions=1' in text,text
        print('PASS Brown leading, embedded, trailing and repeated slashes retain the final word/tag separator; tags cross to UD by the highway')

        # Real CLDR excerpts cover every field class which rejected the ISO639
        # foundation rung. Check the claims as well as the omission counter:
        # declaring a source key must not suppress other subjects' type fields.
        cldr = Path(__file__).resolve().parent / 'fixtures/cldr/supplementalData.xml'
        expected_cldr = [
            ('Hanb', 'compound'), ('Hanb', 'Equivalent', 'Hani Bopo'),
            ('Aran', 'visual'), ('Aran', 'Equivalent', 'Arab'),
            ('Hans', 'subset'), ('Hans', 'Equivalent', 'Hani'),
            ('AC', 'gdp', '50800000'),
            ('AC', 'literacy percent', '99'),
            ('AC', 'population', '940'),
            ('[AC, en]', 'language population percent', '99'),
            ('[AC, en]', 'reference', 'R1020'),
            ('[gregorian, 0]', 'end date', '0-12-31'),
            ('[gregorian, 0]', 'era code', 'bce'),
            ('[gregorian, 0]', 'era alias', 'bc'),
            ('R1020', 'reference', '[missing]'),
        ]
        for workers in (1, 4):
            text = run('ingest', '--claims-tsv', '-j', workers, '-s', 'iso-639', cldr)
            claims = [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            assert sorted(claims) == sorted(expected_cldr), (workers, claims, text)
            assert 'unresolved obligations: 0 ' in text and 'mismatched 0' in text, text
        print('PASS CLDR populations, forward reference keys, script variants and unused era ends across worker counts')

        exceptions = Path(__file__).resolve().parent / 'fixtures/wordnet-exceptions'
        expected_exceptions = [
            ('aardwolves', 'NOUN'), ('[aardwolves, NOUN]', 'base form', 'aardwolf'),
            ('axes', 'NOUN'), ('[axes, NOUN]', 'base form', 'ax'), ('[axes, NOUN]', 'base form', 'axis'),
            ('abetted', 'VERB'), ('[abetted, VERB]', 'base form', 'abet'),
            ('acer', 'ADJ'), ('[acer, ADJ]', 'base form', 'acer'),
            ('best', 'ADV'), ('[best, ADV]', 'base form', 'well'),
        ]
        for workers in (1, 4):
            text = run('ingest', '--claims-tsv', '-j', workers, '-s', 'princeton-wordnet',
                       *(exceptions / name for name in ('noun.exc', 'verb.exc', 'adj.exc', 'adv.exc')))
            claims = [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            assert sorted(claims) == sorted(expected_exceptions), (workers, claims, text)
            assert 'unresolved obligations: 0 ' in text and 'mismatched 0' in text, text
        print('PASS all four WordNet exception categories, multiple base forms and identity forms across worker counts')

        arguments = Path(__file__).resolve().parent / 'fixtures/verbatlas-arguments'
        expected_arguments = [
            ('i46360', 'shadow argument'),
            ('[i46360, shadow argument]', 'Theme', 'bn:00070772n'),
            ('[i46360, shadow argument]', 'Instrument', 'bn:00000902n'),
            ('[i46360, shadow argument]', 'Result', 'bn:00098546a'),
            ('[i46360, shadow argument]', 'Source', 'bn:00021015n'),
            ('i46360', 'implicit argument'),
            ('[i46360, implicit argument]', 'Theme', 'bn:00035378n'),
            ('[i46360, implicit argument]', 'Theme', 'bn:00035596n'),
            ('va:1001f', 'name', 'AUXILIARY'),
            ('va:1001f', 'definition', 'Supporting frame'),
            ('va:1001f', 'short definition', 'Auxiliary.'),
            ('va:0001f', 'name', 'TOLERATE'),
            ('va:0001f', 'definition', 'An agent tolerates a theme'),
            ('va:0001f', 'prototypical synset', 'i46360'),
            ('va:0001f', 'short definition', 'Tolerate.'),
            ('i46360', 'definition', 'Put up with something'),
        ]
        for workers in (1, 4):
            text = run('ingest', '--claims-tsv', '-j', workers, '-s', 'verbatlas',
                       *(arguments / name for name in ('VA_bn2shadow.tsv', 'VA_bn2implicit.tsv', 'VA_frame_info.tsv')))
            claims = [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            assert sorted(claims) == sorted(expected_arguments), (workers, claims, text)
            assert 'unresolved obligations: 0 ' in text and 'mismatched 0' in text, text
        # An extended layout must be rejected rather than silently dropping the
        # fifth argument, which the old three-column recipe did for pairs 2..4.
        overflow = root / 'VA_bn2shadow.tsv'
        overflow.write_text((arguments / overflow.name).read_text(encoding='utf-8').rstrip() +
                            '\tAgent\tbn:00011769n\n', encoding='utf-8')
        rejected = run('ingest', '--claims-tsv', '-s', 'verbatlas', overflow, expected=1)
        assert 'semantic_omissions=2' in rejected, rejected
        print('PASS distinct VerbAtlas argument categories, all role/filler pairs, absent prototypes and overflow rejection')

        annotations = Path(__file__).resolve().parent / 'fixtures/sghatecheck'
        for workers in (1, 4):
            text = run('ingest', '--claims-tsv', '-j', workers, '-s', 'sghatecheck', annotations)
            claims = [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            # Equal judgments from the individual and both supplied aggregates
            # remain three distinct qualified observations, beside the gold.
            assert sorted(claims) == sorted([('A sample test case.', 'hateful')] +
                                            [('A sample test case.', 'non-hateful')] * 3), (workers, claims, text)
            assert 'unresolved obligations: 0 ' in text and 'mismatched 0' in text, text
        print('PASS individual and aggregate SGHateCheck judgments retain distinct source qualifiers and group metadata')

        multiword = Path(__file__).resolve().parent / 'fixtures/propbank-multiword'
        multiword_readings = {}
        slot = '[[[consider.01, take_into_account], A B], A]'
        for workers in (1, 4):
            text = run('ingest', '--claims-tsv', '-j', workers, '-s', 'propbank', multiword)
            claims = [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            for claim in [('consider.01', 'm'),
                          ('[consider.01, 0]', 'argument alias', 'considerer'),
                          ('[consider.01, 0]', 'NOUN'), (slot, 'part of speech', 'VB'),
                          (slot, 'argument number', '0'), (slot, 'lexical content', 'take'),
                          ('[consider.01, take_into_account]', 'source representation', 'Source expression.'),
                          ('[consider.01, take_into_account]', 'target representation', 'Target expression.')]:
                assert claim in claims, (workers, claim, claims)
            assert not any(len(c) == 3 and c[1] in ('identifier vocabulary', 'identifies', 'denotes') for c in claims), claims
            assert 'unresolved obligations: 0 ' in text and 'mismatched 0' in text, text
            multiword_readings[workers] = sorted(claims)
        assert multiword_readings[1] == multiword_readings[4], 'Worker count changed multiword slot identities'
        print('PASS PropBank source categories, scoped argument aliases, multiword slots and representations')

        bias_frames = Path(__file__).resolve().parent / 'fixtures/social-bias-frames'
        expected_bias_frames = [('Sample text.', relation, value) for relation, value in [
            ('target_type', '0.5'),
            ('intent', '1'),
            ('lewd', '0'),
            ('offensive', '0.5'),
            ('target_group', 'group, one'), ('target_group', 'group two'),
            ('target_category', 'category'),
            ('implied_stereotype', 'A quoted "word".'), ('implied_stereotype', 'Ω text'),
            ('source', 'fixture'), ('reported biased implication flag', '0')]]
        for workers in (1, 4):
            text = run('ingest', '--claims-tsv', '-j', workers, '-s', 'social-bias-frames', bias_frames)
            claims = checked_annotations(text, expected_bias_frames, [('Sample text.', 0.5)])
            assert sorted(claims) == sorted(expected_bias_frames), (workers, claims, text)
            assert 'unresolved obligations: 0 ' in text and 'mismatched 0' in text, text
        print('PASS JSON-in-CSV lists decode once, retaining commas, quotes, Unicode and every array member')

        checklist = root / 'train-mhs-choices.tsv'
        checklist.write_text('text\tannotator_id\ttarget_race_asian\ttarget_religion_buddhist\t'
            'annotator_race_asian\tannotator_gender_prefer_not_to_say\tannotator_age\n'
            'Comment.\tworker-A\ttrue\tfalse\tfalse\ttrue\t24\n'
            'Comment.\tworker-B\tfalse\ttrue\ttrue\tfalse\t25\n', encoding='utf-8')
        expected_checklist = [
            ('Comment.', 'target_asian', 'true'),
            ('Comment.', 'target_asian', 'false'),
            ('Comment.', 'target_buddhist', 'true'),
            ('Comment.', 'target_buddhist', 'false'),
        ]
        for workers in (1, 4):
            text = run('ingest', '--claims-tsv', '-j', workers, '-s', 'measuring-hate-speech', checklist)
            claims = [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            assert sorted(claims) == sorted(expected_checklist), (workers, claims, text)
            assert 'unresolved obligations: 0 ' in text and 'mismatched 0' in text, text
        unknown = root / 'train-mhs-unknown.tsv'
        unknown.write_text('text\tannotator_id\ttarget_undocumented\nComment.\tworker-A\ttrue\n', encoding='utf-8')
        rejected = run('ingest', '--no-load', '-s', 'measuring-hate-speech', unknown, expected=1)
        assert 'semantic_omissions=1' in rejected, rejected
        print('PASS target checklists retain false answers and omit crowdworker survey demographics; unknown statistics remain blocked')

        chess = Path(__file__).resolve().parent / 'chess/kinds.pgn'
        chess_readings = []
        for workers in (1, 4):
            for window in (97, 4097, 65536):
                text = run('ingest', '--claims-tsv', '-j', workers, '-s', 'chess-com', chess,
                           extra={'LAPLACE_RECORD_WINDOW_BYTES': str(window)})
                claims = sorted(line for line in text.splitlines() if line.startswith('claim\t'))
                assert len(claims) == 7, (workers, window, text)       # 3 NAGs + 4 game-altitude trajectories: a record is never the subject of a claim
                chess_readings.append(claims)
        assert all(reading == chess_readings[0] for reading in chess_readings), 'PGN read windows changed claims'
        incomplete = root / 'missing-result.pgn'
        incomplete.write_text('[Event "Incomplete"]\n[Result "1-0"]\n\n1. e4 e5\n', encoding='utf-8')
        rejected = run('ingest', '--no-load', '-s', 'chess-com', incomplete, expected=2,
                       extra={'LAPLACE_RECORD_WINDOW_BYTES': '97'})
        assert 'invalid PGN packaging' in rejected, rejected
        variant = root / 'drop-variant.pgn'
        variant.write_text('[Event "Drop syntax"]\n[Variant "Crazyhouse"]\n[Result "*"]\n\n'
                           '1. e4 e5 2. N@f3 B@g2 *\n', encoding='utf-8')
        rejected = run('ingest', '--no-load', '-s', 'chess-com', variant, expected=1,
                       extra={'LAPLACE_RECORD_WINDOW_BYTES': '29'})
        # Crazyhouse is a law (firmware/chess.firmware): this game drops a knight White never took, so it is no game the
        # law plays, and is kept as its text, said, and the source is not published
        assert 'N@f3 is no legal move at ply 3' in rejected and '1 kept as text' in rejected, rejected
        assert 'invalid PGN packaging' not in rejected, rejected
        unread = root / 'bughouse.pgn'
        unread.write_text('[Event "Drop syntax"]\n[Variant "Bughouse"]\n[Result "*"]\n\n'
                          '1. e4 e5 2. N@f3 B@g2 *\n', encoding='utf-8')
        rejected = run('ingest', '--no-load', '-s', 'chess-com', unread, expected=1,
                       extra={'LAPLACE_RECORD_WINDOW_BYTES': '29'})
        assert 'variant Bughouse is in no rules' in rejected and '1 kept as text' in rejected, rejected
        assert 'invalid PGN packaging' not in rejected, rejected
        print('PASS PGN grammar boundaries retain every game; drops illegal under their law and variants no law names parse and remain explicit')

        missing_move = root / 'twic-missing-move.pgn'
        missing_move.write_text('[Event "Missing move fixture"]\n[Result "1-0"]\n\n1. e4 -- 2. Nf3 1-0\n', encoding='utf-8')
        rejected = run('ingest', '--no-load', '-s', 'twic', missing_move, expected=1)
        assert 'incomplete_parts=1' in rejected and '-- is no legal move' in rejected, rejected
        twic_dlq = root / 'twic1999.pgn'
        valid_game = '[Event "Valid TWIC {i}"]\n[Site "Test"]\n[Date "2026.01.01"]\n[Round "{i}"]\n[White "Alpha"]\n[Black "Beta"]\n[Result "1-0"]\n\n1. e4 e5 2. Nf3 Nc6 1-0\n\n'
        twic_dlq.write_text(''.join(valid_game.format(i=i) for i in range(1, 1051)) +
                            '[Event "Missing move fixture"]\n[Result "1-0"]\n\n1. e4 -- 2. Nf3 1-0\n', encoding='utf-8')
        for workers in (1, 4):
            text = run('ingest', '--no-load', '-j', workers, '-s', 'twic', twic_dlq)
            assert 'mismatched 0' in text and 'quarantined 1/1051 records' in text, text
        print('PASS canonical TWIC rejects over-threshold missing moves and quarantines isolated upstream defects within ppm ceiling')

        chemistry = Path(__file__).resolve().parent / 'fixtures/social-chemistry'
        expected_selections = [
            ('First rule.', 'target', 'friend'),
            ('First rule.', 'actor', 'narrator'),
            ('First rule.', 'target', 'friend'),
            ('First rule.', 'actor', 'narrator'),
            ('Second rule.', 'target', 'colleague'),
            ('Second rule.', 'actor', 'no one listed'),
            ('Third rule.', 'target', 'no one listed'),
        ]
        for workers in (1, 4):
            text = run('ingest', '--claims-tsv', '-j', workers, '-s', 'social-chemistry-101', chemistry)
            claims = [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            selections = [claim for claim in claims if len(claim) == 3 and claim[1] in {x[1] for x in expected_selections}]
            assert sorted(selections) == sorted(expected_selections), (workers, claims, text)
            assert 'unresolved obligations: 0 ' in text and 'mismatched 0' in text, text
        invalid_selections = root / 'social-chem-101.v1.0.tsv'
        invalid_selections.write_text('rot\tcharacters\trot-char-targeting\n' +
            ''.join(f'Invalid {i}\tnarrator|friend\t{value}\n' for i, value in
                    enumerate(('char-2', 'char--1', 'char-4294967296'))), encoding='utf-8')
        rejected = run('ingest', '--claims-tsv', '-s', 'social-chemistry-101', invalid_selections, expected=1)
        assert 'semantic_omissions=3' in rejected, rejected
        print('PASS row-local character pointers, explicit no-one answers, absent answers and invalid-index rejection')

        chemistry_dlq = root / 'dlq-chemistry'
        chemistry_dlq.mkdir(parents=True)
        dlq_tsv = chemistry_dlq / 'social-chem-101.v1.0.tsv'
        dlq_tsv.write_text('rot\tcharacters\trot-char-targeting\n' +
            ''.join(f'Valid rule {i}.\tnarrator|friend\tchar-1\n' for i in range(1050)) +
            'Invalid rule.\tnarrator|friend\tchar-2\n', encoding='utf-8')
        for workers in (1, 4):
            text = run('ingest', '--no-load', '-j', workers, '-s', 'social-chemistry-101', dlq_tsv)
            assert 'unresolved obligations: 0 ' in text and 'mismatched 0' in text, text
            assert 'quarantined 1/1051 records' in text and 'quarantined upstream defects: 1 ' in text, text
        print('PASS canonical Social-Chem-101 quarantines isolated invalid character indices within ppm ceiling')

        readings = {}
        for workers in (1, 4):
            text = run('ingest', '--claims', '-j', workers, 'semantic-alignment')
            for claim in ('[duck, NOUN]', '[duck, VERB]', '[duck, laplace-unlisted.987654321]'):
                assert claim in text, (claim, text)
            for forbidden in ('cross-resource mapping', 'identifier vocabulary', ', denotes, ', ', identifies, '):
                assert forbidden not in text, (forbidden, text)
            readings[workers] = sorted(line for line in text.splitlines() if line.startswith('['))
        assert readings[1] == readings[4], 'Worker count changed semantic evidence'
        text = run('ingest', '--claims', 'propbank')
        for sense, description in [('duck.01', 'avoider'), ('duck.02', 'bird')]:
            assert f'[[{sense}, 0], description, {description}]' in text, text
            assert f'[PersonX ducks., [{sense}, 0], PersonX]' in text, text
        assert '[PersonX ducks., [duck.02, 1], PersonY]' in text, text
        assert '[[duck.02, 1], description,' not in text, 'A reference invented a role definition'
        assert 'cross-resource mapping' not in text and 'identifier vocabulary' not in text, text
        # WN-LMF's proposed-ILI marker is absent only in that field: the
        # ordinary English word "in" remains a lexical entry and a sense.
        wordnet = root / 'english-wordnet-proposed.xml'
        wordnet.write_text('''<LexicalResource><Lexicon id="test" label="Test" language="eng">
<LexicalEntry id="entry"><Lemma writtenForm="in" partOfSpeech="n"/><Sense id="sense" synset="wnlmf-new"/></LexicalEntry>
<Synset id="wnlmf-new" ili="in" partOfSpeech="n"><Definition>Unnumbered source concept.</Definition></Synset>
</Lexicon></LexicalResource>''', encoding='utf-8')
        proposed = run('ingest', '--claims', '-s', 'open-english-wordnet', wordnet)
        assert '[in, eng, wnlmf-new]' in proposed and '[wnlmf-new, in]' not in proposed, proposed
        # Acquisition can retain the download beside its extracted directory.
        # Read one release representation, with archive-only hosts supported.
        release = root / 'data/OpenEnglishWordNet-2099-test'
        extracted = release / 'english-wordnet-2099-test.xml'
        extracted.mkdir(parents=True)
        plain = extracted / extracted.name
        plain.write_bytes(wordnet.read_bytes())
        with gzip.open(release / (extracted.name + '.gz'), 'wb') as archive:
            archive.write(wordnet.read_bytes())
        representations = []
        for extracted_present in (True, False):
            if not extracted_present:
                plain.unlink()
                extracted.rmdir()
            text = run('ingest', '--claims-tsv', 'open-english-wordnet')
            assert 'decomposition: 1 files,' in text and 'mismatched 0' in text, text
            representations.append(sorted(line.split('\t')[3:] for line in text.splitlines() if line.startswith('claim\t')))
        assert representations[0] == representations[1], 'Extracted and compressed copies changed the source claims'
        print('PASS one Open English WordNet representation, with extracted preference and compressed fallback')
        constructors = recipes / 'key-constructors'
        constructors.mkdir()
        (constructors / 'source').write_text('name key-constructors\nwitness Declared key constructors\n'
            'class AcademicCurated\nroot $LAPLACE_DATA/constructors\n', encoding='utf-8')
        (constructors / 'constructor.recipe').write_text('name key-constructors\nmatch *.xml\nformat xml\n'
            'thing Entry id\nkey Entry id\ntype Entry.id language node\nthing Pointer name\ncontent name\n'
            'refer target Entry\nrelation "resolves to" target\nattest Pointer target\n', encoding='utf-8')
        absent = root / 'absent.xml'
        present = root / 'present.xml'
        absent.write_text('<Root><Pointer name="reference" target="en"/></Root>', encoding='utf-8')
        present.write_text('<Root><Entry id="en"/><Pointer name="reference" target="en"/></Root>', encoding='utf-8')
        def resolutions(path):
            return [line.split('\t')[3:] for line in run('ingest', '--claims-tsv', '-s', 'key-constructors', path).splitlines()
                    if line.startswith('claim\t') and '\tresolves to\t' in line]
        absent_resolution = resolutions(absent)
        assert absent_resolution == resolutions(present), 'Reference and declaration used different identifier interpretations'
        assert absent_resolution[0][-1] in ('eng', 'language:eng'), absent_resolution
        backlog = recipes / 'forward-backlog'
        backlog.mkdir()
        (backlog / 'source').write_text('name forward-backlog\nwitness Deferred canonical references\n'
            'class AcademicCurated\nroot $LAPLACE_DATA/backlog\n', encoding='utf-8')
        (backlog / 'reading.recipe').write_text('name forward-backlog\nmatch *.xml\nformat xml\n'
            'key Entry id\nthing Entry resolved target required\nthing Entry text\nthing Use text\n'
            'content text\nrefer target Entry\nrelation "points to" target\nattest Use target\n', encoding='utf-8')
        deferred = root / 'backlog.xml'
        expected = [(f'use{i:04}', 'points to', 'canonical') for i in range(1100)]
        deferred.write_text('<Root>' + ''.join(f'<Use text="use{i:04}" target="shared"/>' for i in range(1100)) +
            '<Entry id="shared" target="terminal"/><Entry id="shared" text="later duplicate"/>'
            '<Entry id="terminal" text="canonical"/></Root>', encoding='utf-8')
        for workers, window in ((1, 97), (4, 97), (1, 65536), (4, 65536)):
            text = run('ingest', '--claims-tsv', '-j', workers, '-s', 'forward-backlog', deferred,
                       extra={'LAPLACE_RECORD_WINDOW_BYTES': str(window)})
            claims = [tuple(line.split('\t')[3:]) for line in text.splitlines() if line.startswith('claim\t')]
            assert sorted(claims) == sorted(expected), (workers, window, claims, text)
            assert 'unresolved obligations: 0 ' in text and 'mismatched 0' in text, text
        deferred.write_text('<Root><Use text="unresolved" target="absent"/></Root>', encoding='utf-8')
        rejected = run('ingest', '--claims-tsv', '-s', 'forward-backlog', deferred, expected=1)
        assert 'semantic_omissions=1' in rejected, rejected
        print('PASS long forward-key backlog, chained identities, first-declaration ownership and missing-key rejection across windows and workers')
        manifest = Path(os.environ.get('LAPLACE_MANIFEST', Path(__file__).resolve().parents[2] / 'Laplace-Native/manifest'))
        with (manifest / 'banks.tsv').open(encoding='utf-8') as file:
            closed = {row['list'] for row in csv.DictReader((line for line in file if not line.startswith('#')), delimiter='\t')}
        with (manifest / 'slots/lists.tsv').open(encoding='utf-8') as file:
            open_lists = [row['list'] for row in csv.DictReader(file, delimiter='\t') if row['list'] not in closed]
        all_open = recipes / 'open-identifiers'
        all_open.mkdir()
        (all_open / 'source').write_text('name open-identifiers\nwitness Open vocabulary references\n'
                                          'class AcademicCurated\nroot $LAPLACE_DATA/open-identifiers\n', encoding='utf-8')
        reference_lists = [*open_lists, 'source-defined-vocabulary']
        fields = ['ref_' + name for name in reference_lists]
        (all_open / 'references.recipe').write_text('name open-references\nmatch references.tsv\n'
            'tier row by \\n\nnames word ' + ' '.join(fields) + '\ntier field by \\t\nthing row word\ncontent word\n' +
            ''.join(f'type {field} {name} node\nvalue {name} {field}\nattest row {field}\n'
                    for name, field in zip(reference_lists, fields)), encoding='utf-8')
        references = root / 'data/open-identifiers'
        references.mkdir()
        (references / 'references.tsv').write_text('references\t' + '\t'.join('unlisted-' + name + '.987654321'
                                                                             for name in reference_lists) + '\n', encoding='utf-8')
        text = run('ingest', '--claims', 'open-identifiers')
        for name in reference_lists:
            assert f'[references, unlisted-{name}.987654321]' in text, (name, text)
        assert 'identifier vocabulary' not in text, text
        print(f'PASS all {len(open_lists)} declared open node vocabularies retain uncached references without synthetic identifier vocabulary claims')
        print('PASS shared categories, original notation, open IDs, crosswalks, scoped argument definitions and usages')

        # An unfamiliar closed category is an omission; a source pointer which
        # is simply absent from the cache above is not. Inspection reports both
        # through the real CLI, without an alternative permissive load mode.
        (data / 'canonical.tsv').write_text('bad\tNOT_A_POS\tnew.03\tnew.03\tnew-99\n', encoding='utf-8')
        rejected = run('ingest', '--claims', 'semantic-alignment', expected=1)
        assert 'semantic_omissions=1' in rejected and 'unresolved obligations: 1 ' in rejected, rejected
        (data / 'canonical.tsv').write_text('duck\tNOUN\tlaplace-unlisted.987654321\tduck.03\tnovel-987654321.2\n', encoding='utf-8')
        print('PASS closed vocabulary failures are counted and return failure')


if __name__ == '__main__':
    main()
