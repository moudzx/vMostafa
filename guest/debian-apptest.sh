#!/bin/bash
# Runs inside the Debian VM: real programs, checked with their own benchmark
# tools. tests/apps.sh starts it. The first word of the file /root/apptest
# says what to do:
#   test    run every benchmark and check the results
#   crash   change the database until the VM is killed
#   check   after that: is the database still correct?
# A second word makes "test" much shorter.
read -r what quick </root/apptest || what=test
requests=100000 seconds=30
[ -n "$quick" ] && requests=2000 seconds=8
failed=0
result() {
    if [ "$1" = 0 ]; then
        echo "apptest: ok   $2"
    else
        echo "apptest: FAIL $2"
        failed=1
    fi
}
sql() { su postgres -c "psql -qAt -d bench -c \"$1\""; }

# Money that leaves one table must arrive in the others. pgbench books every
# change four times, so the four sums are equal at any moment.
sums_are_equal() {
    local a b t h
    a=$(sql "select coalesce(sum(abalance), 0) from pgbench_accounts") || return 1
    b=$(sql "select coalesce(sum(bbalance), 0) from pgbench_branches") || return 1
    t=$(sql "select coalesce(sum(tbalance), 0) from pgbench_tellers") || return 1
    h=$(sql "select coalesce(sum(delta), 0) from pgbench_history") || return 1
    echo "apptest: sums $a $b $t $h"
    [ -n "$a" ] && [ "$a" = "$b" ] && [ "$a" = "$t" ] && [ "$a" = "$h" ]
}
wait_for_postgres() {
    for _ in $(seq 300); do
        su postgres -c "pg_isready -q" && return 0
        sleep 1
    done
    return 1
}
cd / || exit 1

case $what in
test)
    systemctl --failed --no-legend --plain | sed 's/^/apptest: failed unit: /'

    redis-benchmark -q -n "$requests" -t set,get,incr,lpush,mset \
        >/tmp/redis 2>&1
    code=$?
    tr '\r' '\n' </tmp/redis | grep "requests per second" |
        sed 's/^/apptest: redis /'
    redis-cli set answer 42 >/dev/null
    [ "$code" = 0 ] && [ "$(redis-cli get answer)" = 42 ] &&
        [ "$(tr '\r' '\n' </tmp/redis | grep -c 'requests per second')" -ge 5 ]
    result $? "Redis"

    ab -q -n "$requests" -c 50 http://127.0.0.1/ >/tmp/nginx 2>&1
    code=$?
    grep -E "^(Requests per second|Failed requests)" /tmp/nginx |
        sed 's/^/apptest: nginx /'
    [ "$code" = 0 ] && grep -q "^Failed requests: *0$" /tmp/nginx &&
        ! grep -q "^Non-2xx" /tmp/nginx
    result $? "Nginx"

    wait_for_postgres
    su postgres -c "dropdb --if-exists bench; createdb bench"
    su postgres -c "pgbench -q -i -s 5 bench" >/tmp/init 2>&1 &&
        su postgres -c "pgbench -c 8 -T $seconds bench" \
            >/tmp/postgres 2>&1
    code=$?
    grep -E "^(tps|number of failed|number of transactions actually)" \
        /tmp/postgres | sed 's/^/apptest: postgres /'
    [ "$code" = 0 ] && sums_are_equal
    result $? "PostgreSQL" ;;
crash)
    wait_for_postgres
    echo "apptest: changing the database"
    # -n: otherwise pgbench first empties the table with the changes
    su postgres -c "pgbench -n -c 8 -T 100000 bench" >/dev/null 2>&1
    failed=1 ;;
check)
    wait_for_postgres && sums_are_equal
    result $? "PostgreSQL after a crash"
    rows=$(sql "select count(*) from pgbench_history")
    echo "apptest: $rows changes were saved" ;;
esac
[ "$failed" = 0 ] && echo "apptest: everything passed"
exit "$failed"
