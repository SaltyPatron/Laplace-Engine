"""Exercise the ordinary native reading path, including the late rules of a large recipe."""
from collections import Counter
from pathlib import Path
import runpy
import sys
import tempfile

helpers = runpy.run_path(str(Path(__file__).with_name("math-inputs.py")))
inspect = helpers["inspect"]


def readings(command, folder):
    lean = folder / "Scopes.lean"
    lean.write_text("""import Demo.Sample
namespace X
section
def nineteen : Nat := 19
end
section Useful
theorem ok : True := by trivial
end Useful
end X
""", encoding="utf-8", newline="\n")
    tree, roles = inspect(command, lean)
    assert (tree, roles) == inspect(command, lean, "alpoge-rh-2026")
    assert [(r, o) for _, r, o in roles] == [
        ("imported module", "Demo.Sample"), ("declared namespace", "X"),
        ("declared identifier", "nineteen"), ("declaration signature", ": Nat"),
        ("implemented by", ":= 19"), ("declared section", "Useful"),
        ("declared identifier", "ok"), ("declaration signature", ": True"),
        ("implemented by", ":= by trivial"), ("ends scope", "Useful"), ("ends scope", "X")
    ], roles
    # Independent UAX #29 controls must be reachable below the record, even
    # when the outer modifier has its own exact source capture.
    lean.write_text("@[to_dual /-- Inner prose. -/]\ndef low : Nat := 0\n"
                    "/- Outer /-- Nested prose. -/ done -/\n", encoding="utf-8", newline="\n")
    content, edges = helpers["paths"](command, lean)
    reached = helpers["descendants"](edges, content)
    control = folder / "Control.txt"
    for value in ("Inner prose.", "Nested prose."):
        control.write_text(value, encoding="utf-8")
        handle, _ = helpers["paths"](command, control)
        assert handle in reached, (value, handle)
    tex = folder / "Manuscript.tex"
    source = r"""\newtheorem{lemma}{Lemma}[section]
\newcommand{\Test}[2][x]{#1+#2}
\NewCommandCopy{\Copy}{\Test}
\def\Triple#1#2#3{#1+#2+#3}
\newenvironment{exercise}{Begin}{End}
\NewEnvironmentCopy{assignment}{exercise}
\input{chapter-one}
\bibliography{library,notes}
\begin{document}
% \label{ignored} $5+6$
\begin{lemma}[My $k$ title]\label{key}
\begin{equation}\label{eq1}
x^2+y^2=z^2
\end{equation}
\end{lemma}
\begin{proof}[Proof of \ref{key}] See \eqref{eq1} and \cite{One,Two}. \end{proof}
\begin{align*}x&=2\\ y&=3\end{align*}
\begin{equation}\begin{pmatrix}a&b\\ c&d\end{pmatrix}\end{equation}
\begin{cases}0 & x<0\\ 1 & x\ge 0\end{cases}
\begin{thebibliography}{1}
\bibitem[First]{One} A book.
\bibitem{Two} Another book.
\end{thebibliography}
\end{document}
"""
    tex.write_text(source, encoding="utf-8", newline="\n")
    root, facts = inspect(command, tex)
    assert (root, facts) == inspect(command, tex, "openai-erh-2026")
    pairs = Counter((r, o) for _, r, o in facts)
    required = {
        ("theorem counter", "[section]"), ("defined macro", r"\\Test"),
        ("argument count", "[2]"), ("default argument", "[x]"),
        ("macro expansion", "{#1+#2}"), ("copies macro", r"{\\Test}"),
        ("macro expansion", "{#1+#2+#3}"), ("argument specification", "#1#2#3"),
        ("environment name", "{assignment}"), ("copies environment", "{exercise}"),
        ("begin expansion", "{Begin}"), ("end expansion", "{End}"),
        ("includes source", "chapter-one"), ("bibliography resource", "library"),
        ("bibliography resource", "notes"), ("environment options", "[My $k$ title]"),
        ("environment options", r"[Proof of \\ref{key}]"), ("defines label", "key"),
        ("defines label", "eq1"), ("references label", "key"), ("references label", "eq1"),
        ("cites", "One"), ("cites", "Two"), ("bibliography key", "One"),
        ("bibliography key", "Two"), ("bibliography label", "[First]"),
    }
    assert all(pairs[pair] == 1 for pair in required), required.difference(pairs)
    assert not any(o == "ignored" for _, _, o in facts)
    formulas = [(s, o) for s, r, o in facts if r == "formula"]
    assert [o for _, o in formulas] == [
        "$k$", r"\\begin{equation}\\label{eq1}\nx^2+y^2=z^2\n\\end{equation}",
        r"\\begin{align*}x&=2\\\\ y&=3\\end{align*}",
        r"\\begin{equation}\\begin{pmatrix}a&b\\\\ c&d\\end{pmatrix}\\end{equation}",
        r"\\begin{pmatrix}a&b\\\\ c&d\\end{pmatrix}",
        r"\\begin{cases}0 & x<0\\\\ 1 & x\\ge 0\\end{cases}"
    ], formulas
    assert all(s.startswith("[math_environment, ") for s, _ in formulas[1:])
    tex.write_text(source.replace("z^2", "z^3"), encoding="utf-8", newline="\n")
    changed, updated = inspect(command, tex)
    assert root != changed
    assert [(r, o) for _, r, o in updated] == [(r, o.replace("z^2", "z^3")) for _, r, o in facts]


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        readings([sys.argv[1]], Path(directory))
