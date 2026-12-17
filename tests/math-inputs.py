"""Exercise the native reader on the same input with and without a corpus."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile


def inspect(command, path, source=None):
    args = command + ["ingest", "--no-load", "--trunks", "--claims-tsv", "-j", "2"]
    if source:
        args.extend(["-s", source])
    result = subprocess.run([*args, str(path)], encoding="utf-8", capture_output=True)
    if result.returncode:
        raise RuntimeError(result.stderr + result.stdout[-600:])
    output = result.stdout + result.stderr
    roots = re.findall(r"^  trunk ([0-9a-f]{32})  ", output, re.M)
    assert len(roots) == 1 and "mismatched 0" in output, output[-600:]
    assert "unresolved obligations: 0 " in output, output[-600:]
    claims = [row.split("\t")[3:] for row in result.stdout.splitlines() if row.startswith("claim\t")]
    return roots[0], claims


def paths(command, path):
    run = subprocess.run([*command, "ingest", "--no-load", "--trunks", "--entities",
                          "-j", "2", str(path)], encoding="utf-8", capture_output=True, check=True)
    root, = re.findall(r"^  trunk ([0-9a-f]{32})  ", run.stdout + run.stderr, re.M)
    edges = {}
    for row in run.stdout.splitlines():
        if row.startswith("path\t"):
            _, parent, tier, *vertices = row.split("\t")
            children = []
            for vertex in vertices:
                child, count = vertex.split("*")
                children.extend([child] * int(count))
            assert int(tier) > 0 and len(children) >= 2
            edges[parent] = children
    return root, edges


def descendants(edges, root):
    pending, seen = [root], set()
    while pending:
        item = pending.pop()
        if item not in seen:
            seen.add(item)
            pending.extend(edges.get(item, ()))
    return seen


def check_lean_groups(command, folder):
    # Positions from the additive statement in Generate.lean. The proof and
    # signature must share an interior wherever the same term recurs.
    source = folder / "groups.lean"
    signature = "(d x y a b : ℝ) (e : d * x = a) (f : d * y = b) : d * (x + y) = a + b"
    source.write_bytes(("theorem add " + signature + " := by rw [mul_add, e, f]\r\n").encode())
    root, tree = paths(command, source)
    plain = folder / "predicate.txt"
    plain.write_bytes(b"declaration signature")
    predicate = inspect(command, plain)[0]
    claim, = [tree[n] for n in descendants(tree, root)
              if len(tree.get(n, ())) == 3 and tree[n][1] == predicate]
    subject, _, value = claim
    assert value in descendants(tree, subject)
    vertices = tree[value]
    assert len(vertices) == 21
    groups = [tree[vertices[i]] for i in (0, 2, 4, 12)]
    assert all(len(g) == 3 for g in groups)
    assert len({(g[0], g[2]) for g in groups}) == 1 and len({g[1] for g in groups}) == 4
    interior = groups[-1][1]
    x, gap, plus, gap2, y = tree[interior]
    assert gap == gap2 == vertices[1] and plus == vertices[-3] and x != y

    source.write_bytes((
        "attribute [instance] Foo.inst\nattribute [local instance] Bar.inst\n"
        "attribute [instance high] Algebra.toModule\n"
        "def combine (x y : ℝ) (z := 0) : F (arg := [x + y]) := mk (x + y)\n"
        "instance [Foo α] : Bar α := ⟨(f (arg := α))⟩\n"
        'def literal := "([)]"\n'
        "theorem nested : True := by exact (/- ) ] -/ sorry)\n"
    ).encode())
    root, facts = inspect(command, source)
    assert [v for _, r, v in facts if r == "declared identifier"] == ["combine", "literal", "nested"], facts
    assert [v for _, r, v in facts if r == "declaration signature"] == [
        "(x y : ℝ) (z := 0) : F (arg := [x + y])", "[Foo α] : Bar α", ": True"], facts
    assert [v for _, r, v in facts if r == "implemented by"][:2] == [
        ":= mk (x + y)", ":= ⟨(f (arg := α))⟩"], facts
    assert [v for _, r, v in facts if r == "contains sorry placeholder"] == ["sorry"]
    assert all(r != "referenced identifier" for _, r, _ in facts)
    same, other = paths(command, source)
    assert same == root and other[interior] == tree[interior]
    parents = {p for p in descendants(other, root) if interior in other.get(p, ())}
    assert vertices[12] in parents and len(parents) == 2


def check_lean_equations(command, folder):
    source = folder / "equations.lean"
    source.write_bytes((
        "inductive Color where\n  /-- The first color. -/\n  | red\n  | blue\n"
        "/-- A second type. -/\ninductive Stage\n| first\n| second\n"
        "def depth : Stage → ℕ\n  | first => 0\n  | second => let x := 1; x\n"
        "def black : Color → Bool\n  | .red | .blue => false\n"
        "theorem bounds (x : ℝ) : |x| ≤ |x| := by exact (fun h => h) le_rfl\n"
        "theorem next : True := by trivial\n"
    ).encode())
    _, facts = inspect(command, source)
    assert [v for _, r, v in facts if r == "declared identifier"] == [
        "Color", "Stage", "depth", "black", "bounds", "next"], facts
    assert [v for _, r, v in facts if r == "declares constructor"] == [
        "red", "blue", "first", "second"], facts
    assert [v for _, r, v in facts if r == "declaration signature"] == [
        ": Stage → ℕ", ": Color → Bool", "(x : ℝ) : |x| ≤ |x|", ": True"], facts
    assert [v for _, r, v in facts if r == "implemented by"] == [
        r"| first => 0\n  | second => let x := 1; x", "| .red | .blue => false",
        ":= by exact (fun h => h) le_rfl", ":= by trivial"], facts

    # Mathlib4 real-world edge cases: doc comments in attributes, nested doc comments
    # in block comments, nested s!"..." interpolated strings, LF line-continued
    # string/interpolated literals (\ + \n), and Lean $x antiquotations in comments.
    mathlib_edge = folder / "mathlib_edge.lean"
    mathlib_edge.write_bytes((
        "/-\n/-! ### Commented section -/\n/-- nested doc -/\n-/\n"
        "--   | `(∑ᶠ $p) =>\n--     `(finsum fun $x => x)\n"
        "@[to_additive /-- See also `add_edge'`. -/]\n"
        'def formatImports (xs : List String) : String :=\n  s!"{xs.map (s!"public import {·}")}"\n'
        'def contMsg (x : String) : String :=\n  m!"first line \\\n    {x} \\\n    third" ++ "plain \\\n    cont"\n'
        "theorem edge_ok : True := by trivial\n"
    ).encode())
    _, edge_facts = inspect(command, mathlib_edge)
    assert [v for _, r, v in edge_facts if r == "declared identifier"] == ["formatImports", "contMsg", "edge_ok"], edge_facts
    assert all(r != "imported module" for _, r, _ in edge_facts), edge_facts
    assert all(r != "formula" for _, r, _ in edge_facts), edge_facts


def check_text(command, folder):
    lean, tex, plain = (folder / ("snippet." + ext) for ext in ("lean", "tex", "txt"))

    def write(file, value):
        file.write_bytes(value.encode("utf-8"))
        return file

    sentence = "The rational case implies the Riemann hypothesis in Mathlib's formulation."
    control, _ = inspect(command, write(plain, sentence))
    for path, text in [(lean, "/-- " + sentence + " -/"), (lean, "/-! " + sentence + " -/"),
                       (lean, "/- " + sentence + " -/"), (lean, "-- " + sentence),
                       (tex, "% " + sentence), (tex, "\\iffalse " + sentence + "\\fi"),
                       (tex, sentence)]:
        assert inspect(command, write(path, text)) == (control, []), text

    body = ("犬 ist ein Wort. Café e\u0301. " * 33 + "\r\n\r\n" + sentence)
    text_id, text_paths = paths(command, write(plain, body))
    assert inspect(command, write(lean, "/--\r\n" + body + "\r\n-/")) == (text_id, [])
    nested = "theorem demo : True := by\n  /- " + body + " -/\n  trivial"
    root, tree = paths(command, write(lean, nested))
    assert text_id in descendants(tree, root)
    for node in descendants(text_paths, text_id) & text_paths.keys():
        assert tree[node] == text_paths[node]
    # The body of the relation must be the syntax subtree inside the declaration.
    predicate, _ = inspect(command, write(plain, "implemented by"))
    triples = [tree[n] for n in descendants(tree, root) if len(tree.get(n, ())) == 3
               and tree[n][1] == predicate]
    (subject, _, implementation), = triples
    assert implementation in descendants(tree, subject)
    assert text_id in descendants(tree, implementation)
    raw_code, _ = inspect(command, write(plain, nested))
    assert raw_code not in tree
    nested = "/- before /- " + sentence + " -/ after -/"
    root, tree = paths(command, write(lean, nested))
    assert control in descendants(tree, root)
    root, tree = paths(command, write(lean, 'def msg := "-- ' + sentence + '"'))
    assert control not in descendants(tree, root)
    # A comment cannot start an active command. Repeated prose has two places.
    paper = ("\\begin{document}\n" + sentence + "\n% " + sentence +
             "\n% \\ref{fake}\n\\ref{real}\n\\end{document}\n")
    root, tree = paths(command, write(tex, paper))
    assert sum(tree.get(p, []).count(control) for p in descendants(tree, root)) >= 2
    _, facts = inspect(command, tex)
    assert [o for _, r, o in facts if r == "references label"] == ["real"]

    # A bare percent ends at EOL even inside a macro definition. Check
    # the indented command on the next line as well as the ignored one.
    for newline in ("\n", "\r\n"):
        body = newline.join((r"\renewcommand{\paragraph}{%", r"  \ref{kept}",
                             r"  % \ref{ignored}", r"  \ref{alsoKept}}"))
        _, facts = inspect(command, write(tex, body))
        assert sorted(o for _, r, o in facts if r == "references label") == ["alsoKept", "kept"]

    # Only LaTeX spans in prose are formula readings.
    expression = r"$\frac{1}{2}$"
    note = ("# A calculation\n\nSee " + expression + " and " + expression +
            ". Ignore `$ignored$`.\n\n```lean\n$fenced$\n```")
    write(lean, "/--\n" + note + "\n-/\ndef literal := \"$string$\"\n")
    _, facts = inspect(command, lean)
    formulas = [(s, o) for s, r, o in facts if r == "formula"]
    expected = (note.replace("\\", "\\\\").replace("\n", "\\n"), expression.replace("\\", "\\\\"))
    # TSV prints the distinct claim once. Its two positions must still be
    # present in the comment record, even if the carrier encoded a run.
    assert formulas == [expected], formulas
    predicate, _ = inspect(command, write(plain, "formula"))

    def formula_values(source):
        root, tree = paths(command, source)
        return {tree[p][2] for p in descendants(tree, root) if len(tree.get(p, ())) == 3
                and tree[p][1] == predicate}

    direct = formula_values(write(tex, "\\begin{document}\n" + expression + "\n\\end{document}"))
    assert len(direct) == 1 and formula_values(lean) == direct
    root, tree = paths(command, lean)
    claim, = [p for p in descendants(tree, root) if len(tree.get(p, ())) == 3 and tree[p][1] == predicate]
    assert any(tree.get(p, []).count(claim) == 2 for p in descendants(tree, root))


def check_project(command, folder):
    def write(path, value):
        path.write_text(value, encoding="utf-8")
        return path

    packages = [
        {"name": "M", "url": "https://example.org/A", "inputRev": "next", "rev": "aa",
         "type": "git", "inherited": False, "subDir": None},
        {"name": "M", "url": "https://example.org/B", "inputRev": "main", "rev": "bb",
         "type": "git", "inherited": True, "subDir": "module"}]
    manifest = write(folder / "lake-manifest.json", json.dumps({"name": "Root", "packages": packages}))
    root, facts = inspect(command, manifest)
    for source in ("openai-erh-2026", "alpoge-rh-2026"):
        assert (root, facts) == inspect(command, manifest, source)
    subjects = {s for s, _, _ in facts}
    assert len(subjects) == len(packages), facts
    for package in packages:
        subject, = [s for s, r, o in facts if r == "package repository" and o == package["url"]]
        pairs = {(r, o) for s, r, o in facts if s == subject}
        assert {("resolved package", "M"), ("resolved revision", package["rev"]),
                ("requested revision", package["inputRev"]), ("package source type", "git"),
                ("inherited dependency", str(package["inherited"]).lower())} <= pairs, pairs
        assert [o for r, o in pairs if r == "resolved revision"] == [package["rev"]]
    assert [o for _, r, o in facts if r == "package subdirectory"] == ["module"]

    note = "Read [the $x$ result](paper.pdf). Ignore `$literal$`."
    page = write(folder / "README.md", "# Notes\n\n" + note +
                 "\n\n```lean\n$fenced$\n```\n")
    root, facts = inspect(command, page)
    assert (root, facts) == inspect(command, page, "openai-erh-2026")
    assert {(r, o) for _, r, o in facts} == {
        ("section heading", "Notes"), ("link destination", "paper.pdf"),
        ("link text", "the $x$ result"), ("formula", "$x$"), ("code language", "lean")
    }, facts
    _, facts = inspect(command, write(folder / "links.lean", "-- " + note + "\n"))
    assert {(r, o) for _, r, o in facts} == {
        ("link destination", "paper.pdf"), ("link text", "the $x$ result"), ("formula", "$x$")
    }, facts

    config = write(folder / "lakefile.toml", '''name = "A"
srcDir = "src"
defaultTargets = ["One", "Two"]
[[require]]
name = "M"
rev = "aa"
[[lean_lib]]
name = "One"
roots = ["X", "Y"]
''')
    root, facts = inspect(command, config)
    assert (root, facts) == inspect(command, config, "alpoge-rh-2026")
    assert {(r, o) for _, r, o in facts} == {
        ("project name", "A"), ("source directory", "src"),
        ("default build target", "One"), ("default build target", "Two"),
        ("required package", "M"), ("requested revision", "aa"),
        ("Lean library", "One"), ("library root", "X"), ("library root", "Y")
    }, facts

    page = write(folder / "README.md", r"""~~~sh
echo '$ignored$'
~~~

~~~bibtex
@misc{K,
  title = {A title},
  howpublished = {\href{https://example.org}{Entry}},
  year = {2001}}
~~~
""")
    _, facts = inspect(command, page)
    pairs = {(r, o) for _, r, o in facts}
    assert {("command name", "echo"), ("bibliography key", "K"),
            ("link destination", "https://example.org"), ("link text", "{Entry}"),
            ("publication year", "{2001}")} <= pairs, pairs
    assert not any(r == "formula" for r, _ in pairs)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("engine")
    p.add_argument("--config")
    args = p.parse_args()
    command = [args.engine]
    if args.config:
        command += ["--config", args.config]
    with tempfile.TemporaryDirectory() as tmp:
        check_lean_groups(command, Path(tmp))
        check_lean_equations(command, Path(tmp))
        check_text(command, Path(tmp))
        check_project(command, Path(tmp))
        tex = Path(tmp) / "unrelated.tex"
        tex.write_bytes((
            "\\newcommand{\\Real}{\\mathbb{R}}\r\n"
            "\\author{Ada}\r\n\\begin{document}\r\n"
            "\\section{Results}\\label{a_b}\r\n"
            "See \\ref{a_b}, again \\ref{a_b}. $x+x$ % \\ref{ignored}\r\n"
            "\\end{document}\r\n"
        ).encode())
        root, facts = inspect(command, tex)
        assert (root, facts) == inspect(command, tex, "openai-erh-2026")
        pairs = {(r, o) for _, r, o in facts}
        assert {("author", "Ada"), ("section heading", "{Results}"),
                ("defines label", "a_b"), ("references label", "a_b"),
                ("formula", "$x+x$"), ("defined macro", r"\\Real")} <= pairs, pairs
        assert ("defined macro", r"\\mathbb") not in pairs and ("references label", "ignored") not in pairs
        # A heading, link or caption can carry its own nested readings.
        tex.write_text(r"""\documentclass{article}
\usepackage{amsmath,hyperref}
\let\Alias\Original
\begin{document}
\section{Known $x$ and \ref{inside}}
\href{https://example.org}{See $y$}
\caption{Result $z$}
\end{document}
""", encoding="utf-8")
        _, nested = inspect(command, tex)
        pairs = {(r, o) for _, r, o in nested}
        assert {("section heading", r"{Known $x$ and \\ref{inside}}"),
                ("references label", "inside"), ("formula", "$x$"),
                ("formula", "$y$"), ("formula", "$z$"),
                ("link destination", "https://example.org"),
                ("link text", "{See $y$}"), ("caption text", "{Result $z$}"),
                ("defined macro", r"\\Alias"), ("aliases macro", r"\\Original"),
                ("uses package", "amsmath"), ("uses package", "hyperref"),
                ("document class", "article")} <= pairs, pairs
        tex.write_text(r"""\begin{document}
See \cite{One,Two}.
\begin{thebibliography}{9}
\bibitem[Display]{One}
A note with \url{https://example.org/note} and $v$.
\bibitem{Two}
A different note.
\end{thebibliography}
\end{document}
""", encoding="utf8")
        _, links = inspect(command, tex)
        by_key = {o: s for s, r, o in links if r == "bibliography key"}
        assert set(by_key) == {o for _, r, o in links if r == "cites"} == {"One", "Two"}, links
        assert "https://example.org/note" in by_key["One"] and "different" not in by_key["One"]
        assert "different" in by_key["Two"] and "https://" not in by_key["Two"]
        assert ("formula", "$v$") in {(r, o) for _, r, o in links}
        tex.write_bytes(b"\\ref{never_defined}\n")
        _, links = inspect(command, tex)
        assert [(r, o) for _, r, o in links] == [("references label", "never_defined")], links
        lean = Path(tmp) / "unrelated.lean"
        lean.write_bytes((
            "import Demo.Facts\n-- sorry\n"
            "theorem first : True := by\n  exact (fact x).def\n"
            "theorem second : True := by\n  sorry\n"
        ).encode())
        root, facts = inspect(command, lean)
        for source in ("openai-erh-2026", "alpoge-rh-2026"):
            assert (root, facts) == inspect(command, lean, source)
        # A spelling in the proof body, including a local variable or tactic
        # keyword, has no independent authority as a resolved declaration.
        assert [(r, o) for _, r, o in facts] == [
            ("imported module", "Demo.Facts"),
            ("declared identifier", "first"),
            ("declaration signature", ": True"),
            ("implemented by", r":= by\n  exact (fact x).def"),
            ("declared identifier", "second"),
            ("declaration signature", ": True"),
            ("implemented by", r":= by\n  sorry"),
            ("contains sorry placeholder", "sorry"),
        ], facts
        identifiers = [o for _, r, o in facts if r == "declared identifier"]
        assert identifiers == ["first", "second"], identifiers
        assert any(r == "imported module" and o == "Demo.Facts" for _, r, o in facts)
        placeholders = [s for s, r, _ in facts if r == "contains sorry placeholder"]
        assert len(placeholders) == 1 and "theorem second" in placeholders[0], placeholders
        original = lean.read_bytes()
        lean.write_bytes(original.replace(b"(fact x)", b"(fact x x)"))
        repeated, updated = inspect(command, lean)
        assert repeated != root and len(updated) == len(facts)
        assert [(r, o) for _, r, o in updated] == [
            (r, o.replace("(fact x)", "(fact x x)")) for _, r, o in facts
        ], updated
        lean.write_bytes(original.replace(b"second", b"other"))
        changed, facts = inspect(command, lean)
        assert changed != root and all(o != "second" for _, _, o in facts)
    print("Lean, LaTeX, Lake and Markdown identity, roles, nested projections and controls passed")


if __name__ == "__main__":
    main()
