"""`after X` orders a run and asks that X be in; it is no request to read X again. A source named whose X is recorded
already (a witness whose trunk begins with X's declared name) passes X over without opening one of its files; one whose
X is not recorded takes X in first, as a chain run does; and X named itself is ingested as asked.

Two sources of its own: A, which reads LinkEmail.txt (unicode's link-email recipe, renamed) and so attests, and B, of
one such file, which says `after A`. What is asserted is the program's summary and child diagnostics; the database is
read only to find A's trunk. A real source is never the prerequisite.
"""
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from check import Fixture  # noqa: E402

CHECK = 'after-recorded'


def main():
    with Fixture(CHECK) as fx:
        link = (fx.recipes / 'unicode/link-email.recipe').read_text(encoding='utf-8')

        def recipe(part):
            return re.sub(r'^name .*$', f'name {CHECK}-{part}-link-email', link, count=1, flags=re.M)
        a, a_root = fx.source('a', 'class StandardsDerived', recipes={'link-email.recipe': recipe('a')})
        (a_root / 'LinkEmail.txt').write_text('E000\nE001\nE000\n', encoding='utf-8', newline='\n')
        b, b_root = fx.source('b', f'class StandardsDerived\nafter {a}', recipes={'link-email.recipe': recipe('b')})
        (b_root / 'LinkEmail.txt').write_text('E002\nE003\n', encoding='utf-8', newline='\n')
        fx.forget()
        logs = fx.work / 'logs/ingest'

        def line(output, source, status):
            return re.search(rf'^[0-9]+ +{re.escape(source)} +{status}', output, re.M)

        plan = fx.run('ingest', '--plan', b)
        assert line(plan.stdout, a, 'planned') and line(plan.stdout, b, 'planned'), plan.stdout
        assert not fx.trunks(a) and not fx.trunks(b)
        assert not list(logs.glob('*.log')), 'a plan created persistent source logs'

        first = fx.run('ingest', '-j', '2', b)
        assert line(first.stdout, a, 'completed') and line(first.stdout, b, 'completed'), first
        assert first.stderr.index('load   ' + a) < first.stderr.index('load   ' + b)
        assert fx.trunks(a) and fx.trunks(b), 'missing source witness'

        second = fx.run('ingest', '-j', '2', b)
        assert line(second.stdout, a, r'recorded .*its files not read'), second
        assert 'load   ' + a not in second.stderr and 'load   ' + b in second.stderr
        assert line(second.stdout, b, 'completed'), second

        explicit = fx.run('ingest', '-j', '2', a, b)
        assert 'load   ' + a in explicit.stderr and 'load   ' + b in explicit.stderr

        # Bare `laplace ingest` (no source names) skips already-recorded non-supersede
        # trunks so an interrupted run resumes where it left off without re-reading them.
        mini = fx.scratch / 'mini-recipes'
        mini.mkdir()
        (mini / 'order').write_text(f'{a}\n{b}\n', encoding='utf-8', newline='\n')
        if (fx.recipes / 'formats').is_dir():
            shutil.copytree(fx.recipes / 'formats', mini / 'formats')
        for name in (a, b):
            shutil.copytree(fx.recipes / name, mini / name)
        fx.run('forget', fx.witness_of(b))
        assert fx.trunks(a) and not fx.trunks(b)
        resumed = fx.run('ingest', '-r', str(mini), '-j', '2')
        assert line(resumed.stdout, a, r'recorded .*in already, its files not read'), resumed
        assert 'load   ' + a not in resumed.stderr and 'load   ' + b in resumed.stderr
        assert line(resumed.stdout, b, 'completed'), resumed
        all_done = fx.run('ingest', '-r', str(mini), '-j', '2')
        assert line(all_done.stdout, a, r'recorded .*in already, its files not read'), all_done
        assert line(all_done.stdout, b, r'recorded .*in already, its files not read'), all_done
        assert 'load   ' + a not in all_done.stderr and 'load   ' + b not in all_done.stderr

        assert not list(logs.glob('*.log')), 'unexpected second copy of console diagnostics'
    print('after-recorded: recorded prerequisites and bare-ingest trunks are passed over unread; explicit names ingest')
    return 0


if __name__ == '__main__':
    sys.exit(main())
