"""Exercise a real writer pool wider than the claim-bucket count.

Run on a host with enough PostgreSQL capacity for the requested concurrency.
Each file contains both identical and distinct content. Compare the physical
closure and testimony before and after changing only the connection budget.
"""
import argparse
import re

from check import Fixture, fingerprint


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--readers', type=int, required=True)
    args = parser.parse_args()
    width = args.readers
    if width <= 16:
        parser.error('use more than 16 readers to exercise the former limit')
    with Fixture('file-pool') as fx:
        name, root = fx.source('shared', 'reads text')
        count = 2 * width + 1
        for i in range(count):
            rows = [f'common header\nshared phrase {j} and independent suffix {i}/{j}\n' for j in range(32)]
            (root / f'part-{i:03d}.txt').write_bytes(''.join(rows).encode('utf-8'))
        fx.forget()
        baseline = None
        for limit in (1, None, width + 1):
            env = {'LAPLACE_INGEST_ONE': '1', 'LAPLACE_DB_POOL_SIZE': str(limit) if limit else ''}
            result = fx.run('ingest', '-j', str(width), name, env=env)
            output = result.stdout + result.stderr
            opened = re.search(r'used (\d+) of (\d+) COPY connections', output)
            writes = re.search(r'(\d+) direct windows, (\d+) simultaneous merges', output)
            if not opened or not writes:
                raise AssertionError('missing file pool receipts')
            actual, capacity = map(int, opened.groups())
            done, peak = map(int, writes.groups())
            expected = min(limit or width, width)
            print(f'pool={limit or "auto"} readers={width} opened={actual}/{capacity} '
                  f'peak={peak} files={done}', flush=True)
            if capacity != expected or actual != expected or done != count or not 1 <= peak <= actual:
                raise AssertionError('incomplete demand, clipped pool, or invalid writer concurrency')
            if expected > 1 and peak < 2:
                raise AssertionError('independent file merges did not overlap')
            trunks = fx.trunks(name)
            if len(trunks) != 1:
                raise AssertionError('missing or ambiguous witness')
            stored = fingerprint(trunks)
            if baseline is not None and baseline != stored:
                raise AssertionError('pool size changed stored content, structure, or testimony')
            baseline = stored
            fx.forget()


if __name__ == '__main__':
    main()
