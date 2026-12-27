"""Round-trip eight PropBank files at two memory budgets.
Each completed file must reach the publisher independently. A tight budget
also forces checkpoints inside files. Both runs must produce identical
canonical rows, geometry, masks, standings and cumulative testimony.
"""
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check import Fixture, fingerprint  # noqa: E402

FRAME = '''<?xml version="1.0" encoding="UTF-8"?>
<frameset><predicate lemma="shared">
<roleset id="shared.01" name="shared description">
<aliases><alias pos="v">shared</alias></aliases>
<roles><role n="0" descr="actor {i}"/><role n="1" descr="theme"/></roles>
<example name="example {i}"><text>They shared the result.</text></example>
</roleset></predicate></frameset>
'''
WINDOWS = re.compile(r'streaming persistence: ([\d,]+) shared working windows')


def main():
    with Fixture('stream-working-set') as fixture:
        name, root = fixture.source('frames', copy_from='propbank')
        for i in range(8):
            (root / f'frame-{i}.xml').write_text(FRAME.format(i=i), encoding='utf-8', newline='\n')
        fixture.forget()
        prints, windows = {}, {}
        # One byte forces checkpoints inside each file. One GiB admits each complete file in a single apply.
        for lane, budget in (('small', 1), ('shared', 1024 * 1024 * 1024)):
            result = fixture.run('ingest', '-j', '2', name,
                                 env={'LAPLACE_WORKING_SET_BYTES': str(budget), 'LAPLACE_RECORD_WINDOW_BYTES': '97'})
            found = WINDOWS.search(result.stderr)
            if not found:
                raise SystemExit(f'stream-working-set: {lane}: no shared working window count\n{result.stderr}')
            windows[lane] = int(found[1].replace(',', ''))
            trunks = fixture.trunks(name)
            if len(trunks) != 1:
                raise SystemExit(f'stream-working-set: {lane}: {len(trunks)} trunks recorded for {name}, not 1')
            prints[lane] = fingerprint(trunks)
            for table in ('entity', 'consensus', 'series'):
                if not re.search(rf'^{table}\|[1-9]\d*\|', prints[lane], re.M):
                    raise SystemExit(f'stream-working-set: {lane}: no {table} rows under the check\'s trunk\n{prints[lane]}')
            print(f'stream-working-set: {lane} budget={budget} bytes, {windows[lane]} shared working windows')
            if lane == 'small':
                fixture.forget()
        if prints['small'] != prints['shared']:
            raise SystemExit('stream-working-set: the two budgets recorded different rows\n'
                             f'small:\n{prints["small"]}\nshared:\n{prints["shared"]}')
        if windows['shared'] != 8 or windows['small'] <= windows['shared']:
            raise SystemExit(f'stream-working-set: windows small={windows["small"]} shared={windows["shared"]}:'
                             ' expected one completed apply per file and extra checkpoints under pressure')
    print('stream-working-set: identical canonical rows, geometry, masks, witnesses, standings and cumulative testimony'
          ' under the check\'s trunk; each file closed independently')
    return 0


if __name__ == '__main__':
    sys.exit(main())
