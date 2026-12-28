"""Infer a missing experiment and revise necessities using real Gregorian date validation."""
import json
import re
import shutil
import sys
from pathlib import Path
from datetime import date

from check import Fixture


def valid(value):
    try:
        date.fromisoformat(value)
        return True
    except ValueError:
        return False


def main():
    with Fixture('contrast') as fx:
        witness = fx.witness('calendar')
        fx.forget()
        relation, obj = 'is valid in', 'Gregorian calendar'
        ids = []

        def observe(values):
            statement = fx.scratch / 'dates.statement'
            statement.write_text(''.join(f'{s}\t{relation}\t{obj}\t{int(valid(s))}\n' for s in values),
                                 encoding='utf-8', newline='\n')
            output = fx.run('witness', '--as', witness, '--class', 'DerivedCalculation', statement).stdout
            trunk = re.search(r'^  its ID, the witness\s+([0-9a-f]{32})$', output, re.M)
            assert trunk, output
            ids.append(trunk[1])

        def read(scope, rel=relation, target=obj):
            return json.loads(fx.run('contrast', '--witness-ids', ','.join(scope),
                                     '--relation', rel, '--object', target).stdout)

        # The fourth state has not been submitted to this witness.
        observe(['2023-02-29', '2023-02-30', '2024-02-30'])
        first = read(ids)
        assert first['status'] == 'incomplete' and first['observed'] == 3 and first['positive'] == 0
        assert first['necessary_count'] is None and all(f['necessary'] is None for f in first['factors'])
        candidate = first['next_candidate']
        assert candidate['status'] == 'unobserved' and candidate['text'] == '2024-02-29'
        assert valid(candidate['text'])
        observe([candidate['text']])
        full = read(ids)
        assert full['status'] == 'identified' and full['observed'] == 4 and full['positive'] == 1
        assert full['states'][full['reference_success']]['id'] == candidate['id']
        assert full['necessary_count'] == 2 and full['necessary_values_jointly_sufficient']
        assert full['next_candidate'] is None
        for factor in full['factors']:
            assert factor['necessary'] and not factor['sufficient']
            assert full['states'][factor['negative_control']]['outcome'] == 'negative'
        assert read(ids[::-1]) == full
        assert read(ids, obj, relation)['status'] == 'no_evidence'

        # A third day supplies successful alternatives to both earlier requirements.
        observe(['2023-02-28', '2024-02-28'])
        extended = read(ids)
        assert extended['status'] == 'identified' and extended['observed'] == 6 and extended['positive'] == 3
        assert extended['necessary_count'] == 0 and len(extended['factors']) == 2
        for factor in extended['factors']:
            assert not factor['necessary']
            assert extended['states'][factor['counterexample']]['outcome'] == 'positive'
        assert read(ids[:1]) == first
        assert read(ids[:2]) == full

        # Start with two opposite observations. The verifier must retain
        # the win after actively measuring both unsuccessful controls.
        profile = Path(__file__).resolve().parents[2] / 'firmware'
        shutil.copyfile(profile / 'substrate.firmware', fx.scratch / 'substrate.firmware')
        policy = (profile / 'coding.firmware').read_text(encoding='utf-8')
        policy = re.sub(r'(?m)^  ooda \d+$', '  ooda 4', policy)
        policy = re.sub(r'(?m)^  contrast .+$', '  contrast valid Gregorian controls', policy)
        fw = fx.scratch / 'calendar.firmware'
        fw.write_text(policy, encoding='utf-8')
        verifier = fx.scratch / 'measure.py'
        verifier.write_text('import datetime, json, sys\n'
                            'with open(sys.argv[1], encoding="utf-8") as f:\n'
                            '    datetime.date.fromisoformat(json.load(f))\n', encoding='utf-8')
        src = fx.scratch / 'state.json'
        src.write_text(json.dumps('2023-02-30'), encoding='utf-8')
        relation, obj = 'valid', 'Gregorian'
        statement = fx.scratch / 'observed.statement'
        values = ['2023-02-30', '2024-02-29']
        statement.write_text(''.join(f'{json.dumps(s)}\t{relation}\t{obj}\t{int(valid(s))}\n' for s in values),
                             encoding='utf-8', newline='\n')
        trunk = re.search(r'^  its ID, the witness\s+([0-9a-f]{32})$', fx.run(
            'witness', '--as', witness, '--class', 'DerivedCalculation', statement).stdout, re.M)
        assert trunk
        command = f'"{Path(sys.executable).as_posix()}" -I -B "{verifier.as_posix()}" "{{file}}"'
        result = fx.run('turn', '--read', '--firmware', fw, '--witness-ids', trunk[1],
                        '--code-file', src, '--lang', 'json', '--verify-cmd', command,
                        '--receipt-stdout', '--', 'Verify the observation.')
        *rounds, final = map(json.loads, result.stdout.splitlines())
        assert [r['origin'] for r in rounds] == ['input', 'recheck', 'control', 'control']
        assert [r['outcome'] for r in rounds] == ['negative', 'positive', 'negative', 'negative']
        assert final['verified'] and final['accepted_id'] == rounds[1]['id']
        assert rounds[-1]['contrast']['necessary_count'] == 2
        assert src.read_text(encoding='utf-8') == json.dumps(values[0])
    print('Verified proposal, controls, revision and scope against Gregorian dates.')


if __name__ == '__main__':
    main()
