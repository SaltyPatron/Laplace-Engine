"""Prove early persistence from the ingest's own receipts on the deployed substrate."""
import json
import re

from check import Fixture, fingerprint


def read(fixture, name, workers, grain, **settings):
    pool_setting = settings.get('LAPLACE_DB_POOL_SIZE', 'auto')
    path = fixture.scratch / f'{name}-{workers}-{pool_setting}.jsonl'
    if path.exists():
        raise AssertionError(f'progress path already exists: {path}')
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
    direct = re.search(r'(\d+) direct windows, (\d+) simultaneous merges', summary)
    slots = re.search(r'(\d+) COPY slots on demand', summary)
    used = re.search(r'used (\d+) of (\d+) COPY connections', summary)
    if not direct or not slots or not used:
        raise AssertionError(f'{name}: missing pool receipt')
    commits, concurrent = map(int, direct.groups())
    pool = min(workers, int(settings.get('LAPLACE_DB_POOL_SIZE', workers)))
    if int(slots[1]) != pool or int(used[2]) != pool or not 1 <= int(used[1]) <= pool or concurrent > int(used[1]):
        raise AssertionError(f'{name}: expected {pool} slots, got {slots[0]}, {used[0]}, peak {concurrent}')
    if starts != int(windows > 0) or (files > workers * 2 and windows + commits < 2):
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
    if not 0 <= early <= handed == commits:
        raise AssertionError(f'{name}: inconsistent handoffs {early}/{handed}/{windows}')
    activity = re.search(r'(\d+) simultaneous readers, (\d+) lane refills', summary)
    if not activity:
        raise AssertionError('missing reader activity counters')
    peak_readers, refills = map(int, activity.groups())
    if peak_readers > workers or refills > handed:
        raise AssertionError(f'{name}: unexpected reader activity {activity.groups()}')
    if handed and (concurrent < 1 or (pool > 1 and concurrent < 2)):
        raise AssertionError(f'{name}: {pool} slots only reached {concurrent} overlapping merges')
    print(f'{name}: {used[0]}, {concurrent} concurrent file merges', flush=True)
    return frames, fingerprint(trunks), handed, early, refills


def check_syntax_team(fx):
    name, root = fx.source('syntax', 'reads tsv')
    # One tree, with quoted characters and mixed-script identifier bytes.
    # Changing the physical descriptor budget cannot introduce a new parent.
    row = ('данные_1\t"資料"\t' + 'a' * 100 + '\r\n').encode()
    count = (4 << 20) // len(row) + 1
    (root / 'rows.tsv').write_bytes(row * count)
    trunks = []
    for threads, budget in ((1, 1 << 20), (4, 1 << 16)):
        result = fx.run('ingest', '--no-load', '--trunks', '-j', str(threads), name,
                        env={'LAPLACE_INGEST_ONE': '1', 'LAPLACE_RECORD_WINDOW_BYTES': str(budget)})
        log = result.stdout + result.stderr
        ids = re.findall(r'\btrunk ([0-9a-f]{32})\s+\S.*rows\.tsv', log)
        team = re.search(r'syntax composition: (\d+) child subtrees on (\d+) workers', log)
        if len(ids) != 1 or not team or int(team[1]) < count or not 1 <= int(team[2]) <= threads:
            raise AssertionError(f'incomplete large syntax traversal: {ids}, {team}')
        if threads > 1 and int(team[2]) < 2:
            raise AssertionError('the large document used only one worker')
        trunks.extend(ids)
        print(f'syntax: {team[1]} subtrees on {team[2]} workers, trunk {ids[0]}', flush=True)
    if trunks[0] != trunks[1]:
        raise AssertionError('syntax identity changed with the reader count or descriptor budget')


def main():
    with Fixture('ingest-handoff') as fx:
        check_syntax_team(fx)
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
            for workers, pool in ([(1, 1), (4, 1), (4, 4)] if name != records else [(1, 1), (4, 4)]):
                frames, actual, handed, early, refills = read(fx, name, workers, 1 << 16,
                                      LAPLACE_DB_POOL_SIZE=str(pool),
                                      **({'LAPLACE_RECORD_WINDOW_BYTES': '1024',
                                          'LAPLACE_WORKING_SET_BYTES': '1'} if name == records and workers == 4 else {}))
                if expected is not None and actual != expected:
                    raise AssertionError(f'{name}: physical scheduling changed stored content or testimony')
                expected = actual
                if name in (files, parts):
                    if workers > 1 and (handed != 13 or refills < 13-workers):
                        raise AssertionError(f'{name}: {handed} handoffs and {refills} refills for 13 files')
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
                      f'{handed} independent, {early} during composition, {refills} refills', flush=True)
                fx.forget()


if __name__ == '__main__':
    main()
