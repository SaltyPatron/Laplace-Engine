#!/usr/bin/env python3
"""Build prepared and generated parsers in one process, retaining per-library stamps."""
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

from prepare_grammar import prepare


def files(root):
    for directory, subdirs, names in os.walk(root, onerror=raise_walk_error):
        subdirs[:] = sorted(set(subdirs) - {'.git', 'node_modules'})
        for name in sorted(names):
            path = Path(directory, name)
            if path.is_file():
                yield path


def raise_walk_error(error):
    raise error


def inputs_key(identity, *roots):
    # Preserve the original stamp encoding across checkouts and runner accounts.
    h = hashlib.sha256(identity.encode())
    for index, root in enumerate(roots):
        h.update(f'root:{index}\0'.encode())
        if not root.exists():
            h.update(b'missing\0')
            continue
        directory = root.is_dir()
        for path in sorted(files(root)) if directory else [root]:
            name = path.relative_to(root).as_posix() if directory else path.name
            h.update(name.encode() + b'\0' + str(path.stat().st_size).encode() + b'\0')
            with path.open('rb') as f:
                for block in iter(lambda: f.read(1024 * 1024), b''):
                    h.update(block)
    return h.hexdigest()


def digest(path):
    with path.open('rb') as f:
        h = hashlib.sha256()
        for block in iter(lambda: f.read(1024 * 1024), b''):
            h.update(block)
        return h.hexdigest()


def matches(stamp, key, output):
    return stamp.is_file() and stamp.read_text().strip() == f'{key} {output}'


def publish(stamp, key, output):
    tmp = stamp.with_name(f'{stamp.name}.{os.getpid()}.tmp')
    tmp.write_text(f'{key} {output}\n')
    tmp.replace(stamp)


def version(cmd):
    if cmd and shutil.which(cmd):
        result = subprocess.run([cmd, '--version'], capture_output=True, text=True)
        if not result.returncode:
            return result.stdout.rstrip('\n')
    return None


def generator(build):
    cli = os.getenv('LAPLACE_TREESITTER_CLI') or 'tree-sitter'
    identity = version(cli)
    if identity:
        return cli, identity
    runtime = (Path(os.environ['LAPLACE_TREESITTER']) if os.getenv('LAPLACE_TREESITTER')
               else Path(os.environ['LAPLACE_DEPSRC']) / 'tree-sitter')
    target = build / 'deps/tree-sitter-cli'
    cli = target / 'release/tree-sitter'
    cargo = runtime / 'Cargo.toml'
    wanted = re.search(r'^version\s*=\s*"([^"]+)"', cargo.read_text(), re.MULTILINE)
    if not wanted:
        raise ValueError(f'Missing pinned version in {cargo}')
    if version(cli) != 'tree-sitter ' + wanted[1]:
        subprocess.run(['cargo', 'build', '--locked', '--release', '--package', 'tree-sitter-cli',
                        '--manifest-path', cargo, '--target-dir', target], check=True)
    return cli, subprocess.check_output([cli, '--version'], text=True).rstrip('\n')


def language(parser):
    pattern = re.compile(rb'TSLanguage \*tree_sitter_([A-Za-z0-9_]+)\((?:void)?\)')
    with parser.open('rb') as f:
        tail = b''
        for data in iter(lambda: f.read(1024 * 1024), b''):
            block = tail + data
            match = pattern.search(block)
            if match:
                return match[1].decode('ascii')
            tail = block[block.rfind(b'\n') + 1:]
    raise ValueError(f'No exported language in {parser}')


class Libraries:
    def __init__(self, out, cc, machine, ext, owner, external):
        self.out, self.cc, self.machine, self.ext = out, cc, machine, ext
        self.compiler = subprocess.check_output([cc, '--version'], text=True).rstrip('\n')
        self.external = external
        self.owned = {p.name for p in owner.iterdir() if p.is_dir()} if owner else set()
        self.is_owner = owner is None
        self.build = Path(os.environ['LAPLACE_BUILD']) if os.getenv('LAPLACE_BUILD') else None
        self.cli = None
        self.generated = self.reused = self.built = 0

    def compile(self, parser, scanners, common, prebuilt=False):
        name = language(parser)
        binary = self.out / f'libtree-sitter-{name}.{self.ext}'
        owned = Path(str(binary) + '.owned')
        if name in self.owned and (prebuilt or self.external or owned.is_file()):
            print(f'Kept grammar {name}: defined in the Engine')
            return
        sources = [parser] + [p for p in (scanners / f'scanner.{s}' for s in ('c', 'cc', 'cpp')) if p.is_file()]
        roots = (parser.parent, scanners, common)
        flags = ['-O2', '-shared', '-w']
        platform = (['-fms-runtime-lib=dll', f'-Wl,/NODEFAULTLIB:libcmt,/EXPORT:tree_sitter_{name}']
                    if self.ext == 'dll' else ['-fPIC'])
        key = inputs_key(f'{self.compiler}|{self.machine}|{" ".join(flags + platform)}', *roots)
        stamp = Path(str(binary) + '.inputs')
        if (binary.is_file() and binary.stat().st_size and stamp.is_file()
                and matches(stamp, key, digest(binary))):
            self.reused += 1
        else:
            tmp = Path(f'{binary}.{os.getpid()}.tmp')
            try:
                subprocess.run([self.cc, *flags, *(f'-I{p}' for p in roots), *platform,
                                '-o', tmp, *sources], check=True)
                output = digest(tmp)
                tmp.replace(binary)
                publish(stamp, key, output)
            finally:
                tmp.unlink(missing_ok=True)
            self.built += 1
            print(f'Built grammar {name}', flush=True)
        if self.is_owner and not owned.exists():
            owned.touch()

    def generate(self, definition, key=None):
        package = definition.parent
        if definition.name == 'grammar.json':
            package = package.parent
        if (package / 'src/parser.c').is_file():
            return
        if (definition.name == 'grammar.js' and not (package / 'tree-sitter.json').is_file()
                and any(package.glob('*/grammar.js'))):
            return  # workspace root, its packages are visited separately
        if self.build is None:
            raise ValueError('Declare LAPLACE_BUILD to generate grammar sources')
        if not self.cli:
            self.cli, self.identity = generator(self.build)
        common = package.parent / 'common'
        generated = self.build / 'deps/grammars' / (key or package.name) / 'src'
        generated.mkdir(parents=True, exist_ok=True)
        stamp = generated.parent / '.generation-inputs'
        parser = generated / 'parser.c'
        inputs = inputs_key(self.identity + '|abi15|native', package, common)
        if (not parser.is_file() or not parser.stat().st_size or
                not matches(stamp, inputs, inputs_key('generated', generated))):
            cmd = [self.cli, 'generate', definition, '--output', generated, '--abi', '15', '--js-runtime']
            if subprocess.run(cmd + ['native']).returncode:
                print(f'Evaluating {definition} with node', flush=True)
                subprocess.run(cmd + ['node'], check=True)
            publish(stamp, inputs, inputs_key('generated', generated))
            self.generated += 1
        self.compile(parser, package / 'src', common)


def main(src, out, cc, machine, ext, owner, external):
    src = Path(src).resolve()
    owner = Path(owner).resolve() if owner else None
    external = Path(external).resolve() if external else None
    lib = Libraries(Path(out), cc, machine, ext, owner if owner != src else None, src == external)
    targets = {'grammar.js': [], 'derivation.json': [], 'parser.c': []}
    for path in files(src):
        if path.name in targets:
            targets[path.name].append(path)
    for definition in targets['grammar.js']:
        lib.generate(definition)
    for manifest in targets['derivation.json']:
        definition = prepare(manifest, external, lib.build / 'deps/grammars/derived', definition_path=True)
        lib.generate(definition, manifest.parent.name)
    for parser in targets['parser.c']:
        if parser.parent.name == 'src':
            lib.compile(parser, parser.parent, parser.parents[2] / 'common', prebuilt=True)
    print(f'Grammars: {lib.built} built, {lib.reused} reused, {lib.generated} generated')


if __name__ == '__main__':
    main(*sys.argv[1:])
