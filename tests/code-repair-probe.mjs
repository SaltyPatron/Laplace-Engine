// Read-only installed-engine probe. Compile candidates, never execute them.
// node tests/code-repair-probe.mjs <laplace executable> <icx executable> [native include/laplace]
import { spawnSync } from 'node:child_process';
import { appendFileSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const script = fileURLToPath(import.meta.url);
const signature = 'constexpr int smaller(int left, int right)';
const expected = 'return left < right ? left : right;';
const controls = [
  ['intact', expected],
  ['delimiter', expected.slice(0, -1)],
  ['identifier', 'return left < right ? lefft : right;'],
  ['logic', 'return left > right ? left : right;'],
  ['empty', ''],
];
const tests = [[4, 9], [7, -2], [0, 0], [-9, -3], [2147483647, -2147483647]];

function run(exe, args) {
  const p = spawnSync(exe, args, { encoding: 'utf8', windowsHide: true });
  if (p.error) throw p.error;
  if (p.signal || p.status === null) throw Error('Child process was interrupted');
  return p;
}

function check(compiler, dir, file) {
  const source = readFileSync(file, 'utf8');
  // The engine edits only the candidate. The oracle is rebuilt separately every round.
  const prefix = signature + ' { ';
  const suffix = ' }\n';
  const body = source.slice(prefix.length, -suffix.length);
  if (!source.startsWith(prefix) || !source.endsWith(suffix) || /[#\\]|\/\*|\/\//.test(body)) {
    return { source, syntax: null, pass: false, log: 'Edit outside the function body or unsupported preprocessor input' };
  }
  const test = join(dir, 'check.cpp');
  const flags = ['-std=c++20', '-fsyntax-only', '-Werror=return-type'];
  const args = process.platform === 'win32' ? flags.map(f => '/clang:' + f) : flags;
  const syntax = run(compiler, [...args, file]);
  if (syntax.status !== 0) return { source, syntax: false, pass: false, log: syntax.stdout + syntax.stderr };
  const checks = tests.map(([a,b]) => 'static_assert(smaller(' + a + ',' + b + ') == ' + Math.min(a,b) + ');');
  writeFileSync(test, source + checks.join('\n') + '\n');
  const result = run(compiler, [...args, test]);
  return { source, syntax: true, pass: result.status === 0, log: result.stdout + result.stderr };
}

const useDeclaration = 'int probe_decl(void) { return sizeof(&lp_text_decompose) != 0; }\n';
function checkHeader(compiler, include, file) {
  const source = readFileSync(file, 'utf8');
  const flags = process.platform === 'win32'
    ? ['/clang:-std=c17', '/clang:-fsyntax-only', '/I' + include]
    : ['-std=c17', '-fsyntax-only', '-I' + include];
  const p = run(compiler, [...flags, file]);
  const syntax = p.status === 0;
  const preserved = source.endsWith(useDeclaration);
  return {source, syntax, pass: syntax && preserved, log: p.stdout + p.stderr +
    (preserved ? '' : 'The original declaration use must be retained.')};
}

function probe(cli, compiler, include) {
  const where = run(cli, ['--where']);
  if (where.status !== 0) throw Error(where.stderr);
  const { release, database_host, database, resolved } = JSON.parse(where.stdout);
  const firmware = process.env.LAPLACE_PROBE_FIRMWARE || resolve(resolved.firmware, '..', 'coding.firmware');
  console.log(JSON.stringify({ release, database_host, database, firmware, tests }));
  let failed = false;
  const cases = include ? [...controls, ['header', useDeclaration]] : controls;
  const selected = process.env.LAPLACE_PROBE_CASES?.split(',');
  for (const name of selected ?? [])
    if (!cases.some(([key]) => key === name)) throw Error('Unknown or unavailable case ' + name);
  for (const [name, body] of cases) {
    if (selected && !selected.includes(name)) continue;
    const dir = mkdtempSync(join(tmpdir(), 'laplace-code-check-'));
    try {
      const header = name === 'header';
      const lang = header ? 'c' : 'cpp';
      const file = join(dir, 'candidate.' + lang);
      const original = header ? body : signature + ' { ' + body + ' }\n';
      if (header) {
        writeFileSync(file, '#include "laplace.h"\n' + original);
        const positive = checkHeader(compiler, include, file);
        if (!positive.pass) throw Error('Header check unavailable ' + positive.log);
      }
      writeFileSync(file, original);
      const before = header ? checkHeader(compiler, include, file) : check(compiler, dir, file);
      if (before.pass !== (name === 'intact') || before.syntax !== ['intact','logic'].includes(name))
        throw Error('Unexpected baseline for ' + name + ' ' + before.log);
      const checker = [process.execPath, script, '--check', compiler, dir, '{file}'];
      if (header) checker.push(include);
      const verify = checker.map(x => '"' + x.replaceAll('\\','/') + '"').join(' ');
      const prompt = header ? 'Add the missing include for the referenced declaration without changing the expression.'
        : 'Return the smaller of the two signed integers, preserving the signature.';
      const scope = process.env.LAPLACE_PROBE_WITNESSES;
      const p = run(cli, ['turn','--read','--firmware',firmware,'--seed','1',
        ...(scope ? ['--witness-ids', scope] : []),'--code-file',file,
        '--lang',lang,'--verify-cmd',verify,prompt]);
      if (!p.stdout.includes('OODA')) throw Error('Repair path unavailable ' + p.stderr + p.stdout);
      const rounds = readFileSync(join(dir, 'rounds.jsonl'), 'utf8').trim().split('\n').map(s => JSON.parse(s));
      const ok = p.status === 0 && /verified 1\b/.test(p.stdout) && rounds.at(-1).pass
        && rounds[0].source === original && readFileSync(file,'utf8') === original
        && (name === 'intact' || rounds.at(-1).source !== original);
      console.log(JSON.stringify({ name, ok, rounds, result: p.stdout.trim(), err: p.stderr.trim() }));
      failed ||= !ok;
    } finally {
      rmSync(dir, { recursive: true });
    }
  }
  if (failed) process.exitCode = 1;
}

if (process.argv[2] === '--check') {
  const [, , , compiler, dir, file, include] = process.argv;
  const { log, ...evidence } = include ? checkHeader(compiler, include, file) : check(compiler, dir, file);
  appendFileSync(join(dir, 'rounds.jsonl'), JSON.stringify(evidence) + '\n');
  process.stderr.write(log);
  process.exitCode = evidence.pass ? 0 : 1;
} else {
  if (![4,5].includes(process.argv.length)) throw Error('Expected laplace and icx paths and optional include directory');
  probe(resolve(process.argv[2]), resolve(process.argv[3]), process.argv[4] && resolve(process.argv[4]));
}
