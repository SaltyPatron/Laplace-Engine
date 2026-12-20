"""Compare a single writer with parallel, range publication on the deployed database."""
import re

from check import Fixture, fingerprint, ids, sql

RECIPE = ('name {name}\nmatch *.tsv\ntier row by \\n\nnames thing value\n'
          'tier field by \\t\nthing row thing\ncontent thing value\n'
          'relation "has value" value\nattest row value\n')
STATS = re.compile(r'attestation publication: (\d+) staged, (\d+) admitted, (\d+) ranges, '
                   r'(\d+) range-indexed leaves, (\d+) active writers, largest (\d+)')


def main():
    with Fixture('publication-ranges') as fixture:
        recipe = RECIPE.format(name=fixture.name('series')[0] + '-reading')
        name, root = fixture.source('series', 'class AcademicCurated', {'reading.recipe': recipe})
        things = ['pageprobe' + chr(97 + i // 26) + chr(97 + i % 26) for i in range(256)]
        (root / 'rows.tsv').write_text(''.join(f'{t}\tpagevalue\n' for t in things + things[::3]),
                                      encoding='utf-8', newline='\n')

        def ingest(writers, grain, replay=False):
            env = {'LAPLACE_DB_POOL_SIZE': str(writers), 'LAPLACE_INGEST_ONE': '1',
                   'LAPLACE_PUBLISH_GRAIN_BYTES': str(grain),
                   'LAPLACE_WORK': str(fixture.scratch / f'work-{writers}')}
            run = fixture.run('ingest', '-j', str(writers), name, env=env)
            log = run.stdout + run.stderr
            if not replay:
                match = STATS.search(log)
                waves = re.findall(r'up to (\d+) writers', log)
                if not match or not waves:
                    raise SystemExit('missing publication counters\n' + log)
                staged, admitted, ranges, indexed, active, largest = map(int, match.groups())
                print(match.group(), 'structure writers', max(map(int, waves)))
                if staged != len(things) or admitted != len(things) or largest < 1:
                    raise SystemExit('unexpected publication counts\n' + log)
                if writers == 1 and (active != 1 or indexed or max(map(int, waves)) != 1):
                    raise SystemExit('expected a single writer and unsplit leaves\n' + log)
                if writers > 1 and (ranges <= 16 or not indexed or active < 2 or max(map(int, waves)) < 2):
                    raise SystemExit('expected multiple writers and independent claim ranges\n' + log)
            trunks = fixture.trunks(name)
            if not trunks:
                raise SystemExit('publication lost its witness')
            claims = ','.join(f"laplace_compose(ARRAY[laplace_text_id('{t}'),laplace_text_id('has value'),"
                              "laplace_text_id('pagevalue')])" for t in things)
            found = sql(f"SELECT count(DISTINCT a.claim) FROM attestation a JOIN consensus c USING (claim)"
                        f" WHERE a.claim=ANY(ARRAY[{claims}]) AND a.witness=ANY({ids(trunks)})")
            if int(found) != len(things):
                raise SystemExit(f'expected {len(things)} claims with standings, found {found}')
            return fingerprint(trunks)

        fixture.forget()
        serial = ingest(1, 1 << 22)
        fixture.forget()
        for replay in (False, True):
            parallel = ingest(4, 1024, replay)
            if serial != parallel:
                raise SystemExit(f'publication state differs (replay={replay})\n{serial}\n{parallel}')
        print('Serial, range and unchanged replay agree\n' + serial)


if __name__ == '__main__':
    main()
