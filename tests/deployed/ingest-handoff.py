"""Prove early persistence from the ingest's own receipts on the deployed substrate."""
import json
import re

from check import Fixture, fingerprint


def read(fixture, name, workers, grain, **settings):
    path = fixture.scratch / f'{name}-{workers}.jsonl'
    env = dict(settings, LAPLACE_INGEST_PROGRESS_PATH=str(path),
               LAPLACE_PUBLISH_GRAIN_BYTES=str(grain), LAPLACE_INGEST_ONE='1')
    result = fixture.run('ingest', '-j', str(workers), name, env=env)
    frames = [json.loads(line) for line in path.read_text(encoding='utf-8-sig').splitlines()]
    totals = [frame['records_done'] for frame in frames]
    completed = sum(frame['records'] for frame in frames if frame['event'] == 'file-composed')
    if totals != sorted(totals) or totals[-1] != completed:
        raise AssertionError(f'{name}: record progress {totals} disagrees with {completed} completed records')
    summary = result.stdout + result.stderr
    handoffs = re.search(r'(\d+) handed-off windows, (\d+) publisher starts', summary)
    if not handoffs:
        raise AssertionError('missing publication worker counters')
    windows, starts = map(int, handoffs.groups())
    files = sum(f['event'] == 'file-start' for f in frames)
    if starts != int(windows > 0) or (files > workers * 2 and windows < 2):
        raise AssertionError(f'{name}: {starts} publisher starts for {windows} windows')
    peak = re.search(r'(\d+) stage merges, largest (\d+) rows, (\d+) estimated payload bytes \(target (\d+)\)', summary)
    if not peak:
        raise AssertionError('missing merge counters\n' + summary)
    calls, rows, size, target = map(int, peak.groups())
    if not calls or not rows or target != grain or size > target:
        raise AssertionError(f'{name}: unexpected merge counts {peak.groups()}')
    trunks = fixture.trunks(name)
    if len(trunks) != 1:
        raise AssertionError(f'{name}: expected a single published trunk, got {trunks}')
    independent = re.search(r'(\d+) independent handoffs, (\d+) while other files still composing', summary)
    if not independent:
        raise AssertionError('missing per-file publication counters')
    handed, early = map(int, independent.groups())
    if not 0 <= early <= handed <= windows:
        raise AssertionError(f'{name}: inconsistent handoffs {early}/{handed}/{windows}')
    return frames, fingerprint(trunks), handed, early


def main():
    with Fixture('ingest-handoff') as fx:
        files, root = fx.source('files', 'reads text')
        for index in range(13):
            (root / f'part-{index:02d}.txt').write_text(
                f'heterogeneous input handoff {index} shared shared\n', encoding='utf-8', newline='\n')
        recipe = (fx.recipes / 'unicode/named-sequences.recipe').read_text(encoding='utf-8')
        parts, pieces = fx.source('parts', recipes={
            'parts.recipe': re.sub(r'^match .*', 'match part-*.txt',
                                   re.sub(r'^name .*', 'name ingest-handoff-parts', recipe, count=1),
                                   flags=re.M)})
        for index in range(13):
            (pieces / f'part-{index:02d}.txt').write_text(
                f'HANDOFF PART {index:04d}; E002 {0xE200 + index:04X}\n', encoding='utf-8', newline='\n')
        # Keep a reader composing while its peers fold their source names.
        # The same worker-local text context must serve both operations.
        with (pieces / 'part-00.txt').open('a', encoding='utf-8', newline='\n') as out:
            for index in range(768):
                out.write(f'HANDOFF LONG PART {index:04d}; E003 {0xE300 + index:04X}\n')
        records, directory = fx.source('records', recipes={
            'sequences.recipe': re.sub(r'^name .*', 'name ingest-handoff-sequences', recipe, count=1)})
        (directory / 'NamedSequences.txt').write_text(
            ''.join(f'HANDOFF TEST {i:04d}; E001 {0xE100 + i:04X}\n' for i in range(768)),
            encoding='utf-8', newline='\n')
        fx.forget()
        for name in (files, parts, records):
            expected = None
            for workers in (1, 4):
                frames, actual, handed, early = read(fx, name, workers, 1 << 16,
                                      **({'LAPLACE_RECORD_WINDOW_BYTES': '1024',
                                          'LAPLACE_WORKING_SET_BYTES': '1'} if name == records and workers == 4 else {}))
                if expected is not None and actual != expected:
                    raise AssertionError(f'{name}: physical scheduling changed stored content or testimony')
                expected = actual
                if name in (files, parts):
                    if workers > 1 and handed < 12:
                        raise AssertionError(f'{name}: only {handed} independent handoffs for three full reader teams')
                    first = next(i for i, frame in enumerate(frames) if frame['event'] == 'file-composed')
                    started = sum(frame['event'] == 'file-start' for frame in frames[:first])
                    if not 0 < started <= 2 * workers or frames[first]['entities'] == 0:
                        raise AssertionError(f'{started} files started before first durable completion, workers={workers}')
                    if frames[-1]['files_done'] != 13:
                        raise AssertionError('the short final group did not finish')
                elif workers == 4:
                    commits = {f['entities'] for f in frames if f['entities'] and
                               f['bytes_done'] < f['bytes_total'] and not f['files_done']}
                    if len(commits) < 2:
                        raise AssertionError('no incremental commits while reading the large file')
                print(f'{name}: {workers} readers, {len(frames)} progress events, '
                      f'{handed} independent, {early} before the team finished', flush=True)
                fx.forget()


if __name__ == '__main__':
    main()
