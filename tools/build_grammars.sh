#!/usr/bin/env bash
# Compile prepared external parsers and Engine-owned grammar definitions.
# Generated sources stay in the declared build tree; libraries are replaced by rename.
set -euo pipefail
SRC=${1:-${LAPLACE_GRAMMAR_SRC:?Declare grammar sources}}
OUT=${2:-${LAPLACE_GRAMMARS:?Declare grammar output}}
SRC=$(cd "$SRC" && pwd)
EXTERNAL_SOURCES=${LAPLACE_GRAMMAR_SRC:-}
if [[ -z "$EXTERNAL_SOURCES" && -n "${LAPLACE_EXTERNAL:-}" ]]; then
  EXTERNAL_SOURCES="$LAPLACE_EXTERNAL/tree-sitter-grammars"
fi
EXTERNAL_SOURCES_RESOLVED=
[[ -z "$EXTERNAL_SOURCES" || ! -d "$EXTERNAL_SOURCES" ]] || EXTERNAL_SOURCES_RESOLVED=$(cd "$EXTERNAL_SOURCES" && pwd)
# Derived providers declare their source dependency once. Use the normal
# Operations lock/provisioner in every build plane, including clean CI hosts.
required=$(python3 -c 'import json,pathlib,sys; print("\n".join(sorted({json.loads(p.read_text())["source"] for p in pathlib.Path(sys.argv[1]).rglob("derivation.json")})))' "$SRC")
if [[ -n "$required" ]]; then
  operations=${LAPLACE_OPERATIONS:-$(dirname "$(dirname "$0")")/../Laplace-Operations}
  [[ -f "$operations/grammars.sh" ]] || { echo 'Pinned derivations require the Operations grammar provisioner' >&2; exit 1; }
  mapfile -t required_sources <<< "$required"
  bash "$operations/grammars.sh" fetch "${EXTERNAL_SOURCES:?Declare pinned external grammar sources}" "${required_sources[@]}"
fi
mkdir -p "$OUT"
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) win=1; ext=dll; CC=${CC:-icx-cc} ;;
  *) win=; ext=so; CC=${CC:-icx} ;;
esac
# The Engine's own definitions (recipes/formats/grammars, derived and patched, what the recipes are written against)
# own their language names: compiling any other source tree into the same output leaves those libraries alone.
OWNER=$(cd "$(dirname "$0")/../recipes/formats/grammars" 2>/dev/null && pwd || true)
if [[ "$SRC" == "$OWNER" && "$(uname -s)" == Linux && -f "$OWNER/../../pdf.recipe" ]]; then
  python3 "$(dirname "$0")/prepare_pdfium.py" "$OUT" "${LAPLACE_BUILD:?Declare the build root}/deps/pdfium"
fi
# One inventory walk, with generation and compilation only on content misses.
exec python3 -B "$(dirname "$0")/grammar_build.py" "$SRC" "$OUT" "$CC" "$(uname -sm)" "$ext" "$OWNER" "$EXTERNAL_SOURCES_RESOLVED"
