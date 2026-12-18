#!/bin/bash
# Where the data is kept is the machine's to say (Laplace-Operations laplace.env), never the code's (Laplace-Engine#59):
# a source whose root names a variable the environment does not set is nowhere, and an ingest of it stops before it
# begins, naming the variable. And a recipe names a native grammar as it names any grammar: the PGN recipe loads and
# reads its games through grammars.c, with nothing in recipe.c naming it.
#   tests/data-root.sh path/to/laplace
set -euo pipefail
set -E; trap 'echo "FAILED: ${BASH_SOURCE[0]}:$LINENO: $BASH_COMMAND" >&2' ERR
L=${1:?usage: tests/data-root.sh path/to/laplace}; here=$(cd "$(dirname "$0")" && pwd)
export LAPLACE_RECIPES=${LAPLACE_RECIPES:-$here/../recipes}
scratch=$(mktemp -d "${TMPDIR:-/tmp}/data-root.XXXXXX"); trap 'rm -rf "$scratch"' EXIT
export LAPLACE_WORK=$scratch
# Missing means absent from every source. The runner's installed client and
# machine settings can otherwise supply real roots even after env -u.
unset LAPLACE_CONFIG LAPLACE_CLIENT_CONFIG LAPLACE_PROFILE
export LAPLACE_MACHINE_ENV="$scratch/absent.env"
fail(){ echo "data-root: $*" >&2; exit 1; }

set +e; out=$(env -u LAPLACE_DATA "$L" ingest --plan iso-639 2>&1); code=$?; set -e
[ "$code" = 2 ] || fail "LAPLACE_DATA unset: exit $code, not 2: $out"
grep -q 'its root names \$LAPLACE_DATA, which the environment does not set' <<<"$out" || fail "LAPLACE_DATA unset: not said: $out"
set +e; out=$(LAPLACE_DATA= "$L" ingest --plan iso-639 2>&1); code=$?; set -e
[ "$code" = 2 ] || fail "LAPLACE_DATA empty: exit $code, not 2: $out"

set +e; out=$(env -u LAPLACE_MODELS "$L" ingest --plan tokenizers 2>&1); code=$?; set -e
[ "$code" = 2 ] || fail "LAPLACE_MODELS unset: exit $code, not 2: $out"
grep -q '\$LAPLACE_MODELS' <<<"$out" || fail "LAPLACE_MODELS unset: not said: $out"

# An explicit root overrides the host. An empty directory is a missing dataset
# (exit 1), distinct from a missing root setting (exit 2) or a live dataset.
python3 -c 'import json,sys; print(json.dumps({"schema":"laplace.config/v1","paths":{"data":sys.argv[1]}}))' "$scratch" > "$scratch/client.json"
code=0
out=$("$L" --config "$scratch/client.json" ingest --plan --one iso-639 2>&1) || code=$?
[[ $code == 1 && $out == *'source iso-639 is not at any of its roots'* ]] || fail "empty configured data root: exit $code: $out"

# Fallback root expansion: LAPLACE_FIDE_LINKS_DIR resolves fide-links even when LAPLACE_DATA is unset.
mkdir -p "$scratch/fide-links"
printf '{"Links":[]}\n' > "$scratch/fide-links/links.json"
out=$(env -u LAPLACE_DATA LAPLACE_FIDE_LINKS_DIR="$scratch/fide-links" "$L" ingest --plan --one fide-links 2>&1) || fail "fide-links fallback root failed: $out"
grep -q 'fide-player-links' <<<"$out" || fail "fide-links fallback root did not match recipe: $out"

# Bare `laplace ingest --plan` skips opt-in sources (agent-transcripts, workspace-code, laplace-operational)
# even when HOME / LAPLACE_SRC are unset.
set +e; out=$(env -u HOME -u LAPLACE_SRC LAPLACE_DATA="$scratch" LAPLACE_MODELS="$scratch" "$L" ingest --plan 2>&1); set -e
grep -qE 'agent-transcripts[[:space:]]+opt-in' <<<"$out" || fail "bare ingest --plan did not skip agent-transcripts as opt-in: $out"

# Read the PGN fixture through the native grammar declared by the recipe.
out=$(LAPLACE_DATA=$scratch "$L" ingest --claims -s chess-com "$here/chess/kinds.pgn" 2>&1) || fail "chess-com's recipe did not read kinds.pgn: $out"
grep -q 'games:' <<<"$out" || fail "kinds.pgn: no games read: $out"
echo "data-root: unset roots stop the ingest; fallback roots resolve; opt-in sources skip on bare ingest; PGN reads natively"
