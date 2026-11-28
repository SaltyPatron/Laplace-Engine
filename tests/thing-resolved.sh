#!/bin/bash
# PredicateMatrix anchors each mapping row on [predicate, role] and emits clean,
# individually queryable cross-resource claims across WordNet, VerbNet, FrameNet,
# PropBank, SUMO, TopOntology, Domain, and ESO (never a flat 23-column tuple dump).
#   tests/thing-resolved.sh path/to/laplace
set -euo pipefail
set -E; trap 'echo "FAILED: ${BASH_SOURCE[0]}:$LINENO: $BASH_COMMAND" >&2' ERR
L=${1:?usage: tests/thing-resolved.sh path/to/laplace}; here=$(cd "$(dirname "$0")" && pwd)
export LAPLACE_RECIPES=${LAPLACE_RECIPES:-$here/../recipes}
scratch=$(mktemp -d "${TMPDIR:-/tmp}/thing-resolved.XXXXXX"); trap 'rm -rf "$scratch"' EXIT
export LAPLACE_WORK=$scratch
fail(){ echo "thing-resolved: $*" >&2; exit 1; }
out=$(LAPLACE_DATA=$scratch "$L" ingest --claims -s predicate-matrix "$here/thing-resolved/PredicateMatrix.v1.3.txt" 2>&1 | tr -d '\r') || fail "ingest failed: $out"
! grep -q 'cross-resource mapping\|identifier vocabulary' <<<"$out" || fail "highway metadata leaked into semantic claims: $out"
grep -qxF '[[first.1.default, arg0], language, eng]' <<<"$out" || fail "row first lost language claim: $out"
grep -qxF '[[first.1.default, arg0], VERB]' <<<"$out" || fail "row first lost UPOS claim: $out"
grep -qxF '[[first.1.default, arg0], lemma, test]' <<<"$out" || fail "row first lost lemma claim: $out"
grep -qxF '[[first.1.default, arg0], thematic role, Agent]' <<<"$out" || fail "row first lost thematic role claim: $out"
grep -qxF '[[first.1.default, arg0], nosuch.99]' <<<"$out" || fail "row first lost pbroleset claim: $out"
grep -qxF '[[second.1.default, arg0], nosuch-0.0]' <<<"$out" || fail "row second lost vnclass claim: $out"
grep -qxF '[[third.1.default, arg0], No_such_frame]' <<<"$out" || fail "row third lost fnframe claim: $out"
grep -qxF '[[third.1.default, arg0], frame element, [No_such_frame, Agent]]' <<<"$out" || fail "row third lost frame-qualified FE claim: $out"
grep -qxF '[[third.1.default, arg0], nosuch.98]' <<<"$out" || fail "row third lost pbroleset claim: $out"
# The missing pointers are counted as absent keys, never as unresolved obligations; NULL cells owe nothing.
grep -q '== unresolved obligations: 0 ' <<<"$out" || fail "empty cells or diagnosed pointers were counted as obligations: $out"
grep -Eq 'predicate-matrix +pbroleset +16_PB_ROLESET +[24]$' <<<"$out" || fail "the two rolesets were not diagnosed: $out"
grep -Eq 'predicate-matrix +fnframe +13_FN_FRAME +[12]$' <<<"$out" || fail "the frame was not diagnosed: $out"
grep -Eq 'predicate-matrix +vnclass +5_VN_CLASS +[12]$' <<<"$out" || fail "the class identifier was not diagnosed: $out"
echo "thing-resolved: ok"
