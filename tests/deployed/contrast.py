"""Infer a missing experiment and revise necessities using real Gregorian date validation."""
import json
import re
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
    print('Verified proposal, controls, revision and scope against Gregorian dates.')


if __name__ == '__main__':
    main()
