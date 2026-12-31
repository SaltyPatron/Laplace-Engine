#!/usr/bin/env bash
# Publication integrity only. Start a private PG18 instance and never use the live DSN.
# bash tests/publication-reconnect.sh MODULAR_RELEASE NATIVE_INCLUDE [--repeat]
# --repeat also publishes the second prompt before replacing the database.
set -euo pipefail
umask 077
tests=$(cd "$(dirname "$0")" && pwd)
root=$(realpath "${1:?expected installed modular release}")
include=$(realpath "${2:?expected Laplace-Native/include}")
case "${3:-}" in
    "") session=reconnect ;;
    --repeat) session=repeat ;;
    *) echo "expected --repeat or no third argument" >&2; exit 2 ;;
esac
bin=$(pg_config --bindir)
work=$(mktemp -d /tmp/laplace-reconnect.XXXXXXXX)
cd "$work"
unset PGHOSTADDR PGSERVICE PGOPTIONS PGSERVICEFILE
export PGDATA="$work/pg" PGHOST="$work" PGPORT=59668 PGUSER="$(id -un)" PGDATABASE=postgres
export LAPLACE_DB_POOL_SIZE=1 OMP_NUM_THREADS=1 LAPLACE_WORK="$work"
export LAPLACE_TIER0="$root/share/prepared/tier0.bin" LAPLACE_FLAGS="$root/share/prepared/tier0.flags"
export LAPLACE_HIGHWAY="$root/share/prepared/tier0.highway" LAPLACE_CHESS="$root/share/prepared/tier0.chess"
export LAPLACE_RECIPES="$root/share/recipes" LAPLACE_MANIFEST="$root/share/manifest"
export LAPLACE_GRAMMARS="$root/share/grammars" LAPLACE_FIRMWARE="$root/share/firmware/program.firmware"
export LD_LIBRARY_PATH="$root/lib:$(pg_config --libdir)${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export LAPLACE_CONNINFO="host=$work port=$PGPORT user=$PGUSER dbname=target"

db() { "$bin/psql" -XwqAt -v ON_ERROR_STOP=1 -h "$work" -p "$PGPORT" "$@"; }
stop_test() { "$bin/pg_ctl" -D "$PGDATA" -m fast -w stop; }
cleanup() {
    if [[ -f "$PGDATA/postmaster.pid" ]]; then stop_test || return 1; fi
    cd /
    if [[ "$work" =~ ^/tmp/laplace-reconnect\.[a-zA-Z0-9]{8}$ ]]; then rm -rf -- "$work"; fi
}
trap cleanup EXIT
start_test() {
    "$bin/pg_ctl" -D "$PGDATA" -l "$work/postgres.log" -o "-h '' -k $work -p $PGPORT" -w start ||
        { tail "$work/postgres.log"; exit 1; }
    [[ "$(db -c "SELECT current_setting('data_directory'), current_setting('listen_addresses')")" == "$PGDATA|" ]]
}
"${CC:-icx}" -std=gnu17 -fp-model=precise -ffp-contract=off -march=x86-64-v2 \
    -I"$include" -I"$tests/../src/forward" "$tests/publication-reconnect.c" \
    -L"$root/lib" -llaplace_engine_abi -o writer
"$bin/initdb" -D "$PGDATA" -E UTF8 --locale=C --no-sync --auth-local=trust --auth-host=reject >/dev/null
start_test
db -c 'CREATE DATABASE target'
db -d target -c 'CREATE EXTENSION laplace CASCADE'
db -c 'CREATE DATABASE replacement TEMPLATE target'
db -c 'CREATE DATABASE fresh TEMPLATE target'
participant=closure-participant

# After a restart, the previous connection may surface one explicit failed request.
turn() {
    local session=$1 retry=$2 line
    while :; do
        printf '%s\n' "$session" >&"${WRITER[1]}"
        read -r -t 60 line <&"${WRITER[0]}"
        echo "$session $line"
        [[ "$line" == "turn 0 0 1 "* ]] && return 0
        [[ "$retry" == yes && "$line" == "turn 1 1 0 "* ]] || return 1
        retry=no
    done
}
failed=0
audit() {
    local result epoch entities has_user holders missing
    result=$(db -d "$1" -v actor="$participant" <<'SQL'
WITH actor AS (SELECT laplace_text_id(:'actor'::text) AS id)
SELECT laplace_publication_epoch(), (SELECT count(*) FROM entity),
       EXISTS (SELECT FROM entity e WHERE e.id=actor.id),
       (SELECT count(*) FROM physicality WHERE path @> ARRAY[actor.id]),
       laplace_audit_admitted('disposition') #>> '{closure,unresolved_references}' FROM actor;
SQL
)
    IFS='|' read -r epoch entities has_user holders missing <<< "$result"
    echo "$2 epoch=$epoch entities=$entities participant=$has_user parents=$holders unresolved=$missing"
    [[ "$epoch" == 0 && "$entities" -gt 0 && "$holders" -gt 0 ]] || exit 1
    if [[ "$has_user" != t || "$missing" != 0 ]]; then failed=1; fi
    last_count=$entities
}

cold=$(echo second | LAPLACE_CONNINFO="host=$work port=$PGPORT user=$PGUSER dbname=fresh" timeout 60 ./writer "$participant")
echo "cold $cold"
[[ "$cold" == "turn 0 0 1 "* ]]
audit fresh fresh-handle
cold_count=$last_count

coproc WRITER { timeout 180 ./writer "$participant"; }
pid=$WRITER_PID
turn first no
audit target initial
stop_test
start_test
turn "$session" yes
audit target same-database
stop_test
start_test
db -c 'ALTER DATABASE target RENAME TO previous'
db -c 'ALTER DATABASE replacement RENAME TO target'
turn second yes
audit target replaced-database
fd=${WRITER[1]}
exec {fd}>&-
wait "$pid"

[[ "$cold_count" == "$last_count" && "$failed" == 0 ]] || {
    echo "Publication closure or count changed with handle reuse" >&2
    exit 1
}
