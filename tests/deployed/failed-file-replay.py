"""Rejected Native readings fail again on replay and publish no witness; after a real correction the reading is
published, and an unchanged replay says nothing again and leaves the testimony exactly as it was.

Scope: two check sources, check-failed-file-replay-pgn (a PGN game with a missing move, then corrected) and
check-failed-file-replay-category (a part-of-speech tag no tagset lists, then NOUN). Where the original counted
DISTINCT witness over the whole attestation table, the check counts the trunks recorded for its own source
(check.Fixture.trunks: none while rejected, one once corrected), and reads laplace_contained_series under that trunk
alone. Each source is ingested alone (LAPLACE_INGEST_ONE=1, as the original did; neither names `after`), so the
rejection's diagnostic and exit status are the ingest's own.
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check import Fixture, check_reuse, ids, sql  # noqa: E402

CASES = [
    ('pgn', 'twic-invalid.pgn', 'grammar pgn\nrecords played\n',
     '[Event "Missing move"]\n[Result "1-0"]\n\n1. e4 -- 2. Nf3 1-0\n',
     '[Event "Corrected moves"]\n[Result "1-0"]\n\n1. e4 e5 2. Nf3 1-0\n', 'incomplete_parts=1'),
    ('category', 'words.tsv',
     'tier row by \\n\nnames word pos\ntier field by \\t\nthing row word\n'
     'content word\ntype pos upos\nvalue upos pos\nattest row pos\n',
     'duck\tNOT_A_POS\n', 'duck\tNOUN\n', 'semantic_omissions=1'),
]


def main():
    with Fixture('failed-file-replay') as fixture:
        sources = []
        for part, filename, body, rejected, corrected, diagnostic in CASES:
            name, root = fixture.source(part, 'class StructuredCorpus', recipes={
                'content.recipe': f'name {fixture.name(part)[0]}-content\nmatch {filename}\n' + body})
            sources.append((name, root / filename, rejected, corrected, diagnostic))
        fixture.forget()

        def ingest(name, expected, **env):
            result = fixture.run('ingest', '-j', '4', name, check=False, timeout=300, env={'LAPLACE_INGEST_ONE': '1', **env})
            output = result.stdout + result.stderr
            if result.returncode != expected:
                raise SystemExit(f'failed-file-replay: ingest {name} exited {result.returncode}, not {expected}\n{output}')
            return output

        for name, path, rejected, corrected, diagnostic in sources:
            # Force a real committed window before the malformed game. The fixture
            # directory gives its event a new identity even on a repeated run.
            prefix = ''
            window = {}
            if path.suffix == '.pgn':
                prefix = corrected.replace('Corrected moves', fixture.scratch.name) + '\n'
                window = dict(LAPLACE_RECORD_WINDOW_BYTES='1', LAPLACE_WORKING_SET_BYTES='1')
            path.write_text(prefix + rejected, encoding='utf-8', newline='\n')
            for attempt in range(2):
                output = ingest(name, 1, **window)
                if diagnostic not in output:
                    raise SystemExit(f'failed-file-replay: {name} attempt {attempt}: no {diagnostic}\n{output}')
                if fixture.trunks(name):
                    raise SystemExit(f'failed-file-replay: {name}: a rejected replay published its source')
                if 'attestation publication:' in output:
                    raise SystemExit(f'failed-file-replay: {name}: rejection ran publication\n{output}')
                if prefix and attempt == 0:
                    maintenance = [line for line in output.splitlines() if line.startswith('GIN maintenance:')]
                    if len(maintenance) != 1:
                        raise SystemExit(f'failed-file-replay: {name}: expected one final GIN sweep\n{output}')
                    pending = sql(
                        "SELECT COALESCE(SUM(pending_pages), 0) FROM laplace_pending_gin_indexes("
                        "ARRAY(SELECT inhrelid FROM pg_inherits WHERE inhparent = 'public.physicality'::regclass), 1)"
                    )
                    if pending != '0':
                        raise SystemExit(f'failed-file-replay: {name}: rejection left {pending} pending GIN pages\n{output}')
                    print(maintenance[0])
            path.write_text(prefix + corrected, encoding='utf-8', newline='\n')
            ingest(name, 0)
            trunks = fixture.trunks(name)
            if len(trunks) != 1:
                raise SystemExit(f'failed-file-replay: {name}: {len(trunks)} trunks recorded after correction, not 1')
            query = ('SELECT jsonb_agg(to_jsonb(s) ORDER BY claim,dependence_root)'
                     ' FROM laplace_contained_series(' + ids(trunks) + ') s')
            before = sql(query)
            if before in ('', 'null'):
                raise SystemExit(f'failed-file-replay: {name}: the corrected reading published no testimony')
            journal = fixture.scratch / f'{name}-replay.jsonl'
            replay = ingest(name, 0, LAPLACE_INGEST_PROGRESS_PATH=str(journal))
            check_reuse(journal, 1, unchanged=True)
            if fixture.trunks(name) != trunks or sql(query) != before:
                raise SystemExit(f'failed-file-replay: {name}: the accepted file lost its exact cached replay\n{replay}')
    print('failed-file-replay: rejected replays failed twice without a witness; corrected readings published and replayed exactly (2 cases)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
