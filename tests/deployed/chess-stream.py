"""Check named array and PGN boundaries through real recipe admission and publication."""
import gzip
import json
from check import Fixture, fingerprint, ids, sql

PLAYERS = [
    dict(FideId='98765432101', Name='BoundaryA', Federation='XYZ', Standard=1871, Rapid=0, Blitz=0, BirthYear=0),
    dict(FideId='98765432102', Name='BoundaryB', Federation='XYZ', Standard=0, Rapid=1831, Blitz=0, BirthYear=0),
    dict(FideId='98765432103', Name='BoundaryC', Federation='XYZ', Standard=0, Rapid=0, Blitz=1968, BirthYear=0),
]
GAME = '''[Event "Array boundary {i}"]
[Site "Check"]
[Date "2025.10.01"]
[Round "{i}"]
[White "BoundaryA"]
[Black "BoundaryB"]
[WhiteFideId "98765432101"]
[BlackFideId "98765432102"]
[Result "1-0"]

1. e4 e5 2. Nf3 Nc6 1-0

'''


def ingest(fx, name, count, quantum, budget):
    path = fx.scratch / f'{name}-{quantum}.jsonl'
    fx.run('ingest', '-j', '2', name, env={
        'LAPLACE_WORKING_SET_BYTES': str(budget), 'LAPLACE_RECORD_WINDOW_BYTES': str(quantum),
        'LAPLACE_INGEST_PROGRESS_PATH': str(path)})
    events = [json.loads(line) for line in path.read_text(encoding='utf-8-sig').splitlines()]
    totals = [event['records'] for event in events if event['event'] == 'file-composed']
    if totals != [count]:
        raise AssertionError(f'{name} reported {totals}, expected one file with {count} records')
    trunks = fx.trunks(name)
    if len(trunks) != 1:
        raise AssertionError(f'{name} has {len(trunks)} trunks')
    return trunks, fingerprint(trunks)


def registrations(trunks):
    def text(value):
        return f"laplace_text_id('{value}')"
    def compose(*atoms):
        return 'laplace_compose(ARRAY[' + ','.join(atoms) + '])'
    expected, excluded = [], []
    for player in PLAYERS:
        subject = compose(text('FIDE'), text(player['FideId']))
        expected.append(compose(subject, text('FIDE registered player name'), text(player['Name'])))
        for field in ('Standard', 'Rapid', 'Blitz'):
            bucket = expected if player[field] else excluded
            bucket.append(compose(subject, text(f'FIDE {field.lower()} rating'), text(player[field])))
    rows = sql(f"SELECT count(DISTINCT claim) FILTER (WHERE claim IN ({','.join(expected)})),"
               f"count(*) FILTER (WHERE claim IN ({','.join(excluded)})) "
               f"FROM laplace_contained_series({ids(trunks)})")
    if rows.split('|') != [str(len(expected)), '0']:
        raise AssertionError(f'FIDE identity, rating or zero-value omission failed {rows!r}')


def main():
    with Fixture('chess-stream') as fx:
        ratings, root = fx.source('players', copy_from='fide')
        path = root / 'rating-list.snapshot.json.gz'
        raw = json.dumps(dict(SourceUrl='[\\"]', Players=PLAYERS, Version=1), indent=2).encode()
        path.write_bytes(gzip.compress(raw, mtime=0))
        games, root = fx.source('games', copy_from='twic')
        (root / 'twic-games.pgn').write_text(''.join(GAME.format(i=i) for i in range(1, 6)), encoding='utf-8')
        fx.forget()
        for source, count in [(ratings, len(PLAYERS)), (games, 5)]:
            first = ingest(fx, source, count, 97, 1)
            if source == ratings:
                registrations(first[0])
            fx.forget(fx.witness_of(source))
            second = ingest(fx, source, count, 1048576, 1 << 30)
            if first != second:
                raise AssertionError(f'{source} changed canonical data across windows')
            fx.forget(fx.witness_of(source))
            print(f'{source} published {count} records with identical canonical fingerprints')
        for broken in (raw[:-2], raw.replace(b'},', b'} ', 1), raw.replace(b'Players', b'Other')):
            path.write_bytes(gzip.compress(broken, mtime=0))
            result = fx.run('ingest', '-j', '2', ratings, check=False,
                            env={'LAPLACE_RECORD_WINDOW_BYTES': '97'})
            if not result.returncode or 'compiled packaging grammar' not in result.stderr or fx.trunks(ratings):
                raise AssertionError('invalid array did not fail cleanly')
        print('Malformed envelope, missing separator and absent member rejected')


if __name__ == '__main__':
    main()
