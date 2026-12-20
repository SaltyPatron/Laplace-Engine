"""Check real phrase witnesses and their stability across requested firmware variations.

Pass pairs chosen from the loaded recipe's lexicalizations and a separately
checked unsupported observation. The two claim paths and their shared concept
are checked against the database independently of the turn's receipt.
"""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time

def require(ok, message):
    if not ok:
        raise RuntimeError(message)

def verify_source(db, step, prompt, answer, timeout):
    # The supported case is a lexical projection from one sense to another.
    # Do not infer meaning from either spelling or from shared containment.
    sql = """
    WITH strands AS (
        SELECT p.entity, laplace_parts(p.path) AS v
        FROM physicality p JOIN consensus c ON c.claim=p.entity
        WHERE p.entity IN (:'origin'::blake3, :'terminal'::blake3)
          AND c.matches>0
    ), senses AS (
        SELECT entity,laplace_parts(path) AS v FROM physicality
        WHERE entity IN (:'src'::blake3, :'dst'::blake3)
    )
    SELECT EXISTS (
        SELECT FROM strands a, strands b, senses s, senses t
        WHERE a.entity=:'origin'::blake3 AND b.entity=:'terminal'::blake3
          AND s.entity=:'src'::blake3 AND t.entity=:'dst'::blake3
          AND cardinality(a.v)=3 AND cardinality(b.v)=3
          AND a.v[1]=laplace_text_id(:'prompt') AND b.v[1]=laplace_text_id(:'answer')
          AND a.v[2]=b.v[2] AND a.v[3]=s.entity AND b.v[3]=t.entity
          AND s.v[1]=a.v[1] AND t.v[1]=b.v[1]
          AND s.v[3]=:'concept'::blake3 AND t.v[3]=s.v[3]);
    """
    args = ['psql', '-X', '-w', '-Atq', '-v', 'ON_ERROR_STOP=1', '-d', db]
    for name, value in dict(prompt=prompt, answer=answer,
                            origin=step['lexical_source_claim'], terminal=step['claim_id'],
                            src=step['lexical_source_sense'], dst=step['lexical_target_sense'],
                            concept=step['lexical_concept']).items():
        args.extend(['-v', f'{name}={value}'])
    res = subprocess.run(args, input=sql, encoding='utf8', capture_output=True, timeout=timeout)
    require(res.returncode == 0 and res.stdout.strip() == 't', (prompt, step, res.stderr))

def run(args, prompt, expected, firmware, width, fan):
    cmd = [args.engine, 'turn', '-d', args.db, '--read', '--seed', '1',
           '--firmware', str(firmware), '--receipt-stdout', '--', prompt]
    start = time.perf_counter()
    res = subprocess.run(cmd, capture_output=True, encoding='utf8', timeout=args.timeout)
    ms = round((time.perf_counter()-start)*1000, 2)
    require(res.returncode == 0, (prompt, res.stderr))
    events = [json.loads(line) for line in res.stdout.splitlines() if line.startswith('{')]
    by_name = {e['event']: e for e in events}
    answer, work = by_name['realize'], by_name['work']
    steps = [e for e in events if e['event']=='step']
    require(not work['truncated'] and not by_name['witness']['witnessed'], (prompt, events))
    require(answer['text'] == expected, (prompt, answer))
    if expected:
        require(len(steps)==1 and by_name['obligations']['remaining']==0 and
                answer['disposition'].startswith('complete:'), (prompt, events))
        verify_source(args.db, steps[0], prompt, expected, args.timeout)
    else:
        require(not steps and answer['disposition'].startswith('abstained:'), (prompt, events))
    print(json.dumps(dict(prompt=prompt, breadth=width, pull_fan=fan, text=answer['text'], ms=ms,
                          decision=answer['decision_id'], work=work, steps=steps,
                          roles=by_name['resolve']['roles'], grounding=by_name.get('grounding'),
                          obligations=by_name.get('obligations'), frontier=by_name.get('frontier'),
                          scan=by_name.get('scan_plan'))), flush=True)
    # A firmware edit changes its content ID. Compare actual evidence,
    # eligibility and decisions independently of that identifier and time.
    decision = (answer['text'], answer['disposition'], steps, by_name.get('obligations'),
                by_name['resolve']['roles'])
    return decision, by_name.get('grounding'), by_name.get('scan_plan')

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('engine')
    p.add_argument('--db', required=True)
    p.add_argument('--pair', action='append', nargs=2, required=True)
    p.add_argument('--unsupported', action='append', required=True)
    p.add_argument('--breadth', type=int, action='append', required=True)
    p.add_argument('--pull-fan', type=int, action='append', default=[],
                   help='also compare supported lexical proofs and roles at this pull fan')
    p.add_argument('--timeout', type=float, required=True, help='external test guard, seconds per process')
    args = p.parse_args()
    os.environ['PGOPTIONS'] = os.getenv('PGOPTIONS','')+' -c default_transaction_read_only=on'
    os.environ['PGCLIENTENCODING'] = 'UTF8'
    program = Path(__file__).resolve().parents[1]/'firmware/program.firmware'
    source = program.read_text(encoding='utf8')
    baseline = {}
    with tempfile.TemporaryDirectory() as temp:
        variants = [(w, None) for w in [None, *args.breadth]] + [(None, f) for f in args.pull_fan]
        for width, fan in variants:
            fw = program
            if width is not None:
                text, n = re.subn(r'(?m)^([ \t]*breadth[ \t]+)\d+$', lambda m: m[1]+str(width), source)
                require(n == 1 and width>0 and text!=source, 'choose a different, positive width')
                fw = Path(temp)/f'width-{width}.firmware'
                fw.write_text(text, encoding='utf8')
            if fan is not None:
                prefix, sep, pull = source.partition('\nfor pull\n')
                text, n = re.subn(r'(?m)^([ \t]*fan[ \t]+)\d+$', lambda m: m[1]+str(fan), pull)
                require(sep and n == 1 and fan>0 and text!=pull, 'choose a different, positive pull fan')
                fw = Path(temp)/f'pull-{fan}.firmware'
                fw.write_text(prefix+sep+text, encoding='utf8')
            for prompt, expected in args.pair+[(x,'') for x in args.unsupported]:
                result=run(args,prompt,expected,fw,width,fan)
                reference=baseline.setdefault(prompt,result)
                # A different observation fan can require an extra probe.
                # Its scheduling is distinct from the proof of the answer.
                if fan is None:
                    require(reference==result,(prompt,'worker block changed result'))
                else:
                    require(reference[0]==result[0],(prompt,fan,'pull fan changed result or roles'))

if __name__=='__main__':
    main()
