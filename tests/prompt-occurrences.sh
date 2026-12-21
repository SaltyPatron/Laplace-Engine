#!/usr/bin/env bash
# Check the CLI against independently decomposed word and layout identities.
set -euo pipefail
engine=${1:?supply the Engine executable}
export LAPLACE_CONNINFO='host=127.0.0.1 port=1 dbname=unavailable connect_timeout=1'
declare -A ids=()
identity() {
  local output
  output=$(timeout 30 "$engine" text "$1")
  [[ $output =~ ^entity[[:space:]]+([0-9a-f]{32})[[:space:]] ]] || {
    echo 'Missing Native entity identity' >&2; return 1;
  }
  printf '%s\n' "${BASH_REMATCH[1]}"
}
check() {
  local text=$1 part root observed
  local -a expected=()
  shift
  for part in "$@"; do
    if [[ ! -v ids[$part] ]]; then ids[$part]=$(identity "$part"); fi
    expected+=("${ids[$part]}")
  done
  root=$(identity "$text")
  observed=$(timeout 30 "$engine" text --segments "$text")
  jq -e --arg root "$root" --args '.entity == $root and .segments == $ARGS.positional' \
    "${expected[@]}" <<<"$observed" >/dev/null || {
      echo "Unexpected identity or segment order for $# occurrences" >&2; return 1;
    }
}
check 'What is a cat?' What ' ' is ' ' a ' ' cat '?'
check cat cat
check 'a a' a ' ' a
check $'cafe\u0301 猫' $'cafe\u0301' ' ' 猫
check $'One.\n\nTwo!' One . $'\n' $'\n' Two '!'
# The old 256-position buffer would lose the last three operands.
words=(word)
for ((i=1; i<130; i++)); do words+=(' ' word); done
printf -v prompt '%s' "${words[@]}"
check "$prompt" "${words[@]}"
echo 'PASS canonical prompt identities, layout, Unicode and all 259 ordered occurrences'
