# The most important test: something fails at each of 12 points of a migration.
# tests/m7.sh reads this file. The variables come from migrate-refuse.sh.
#
# "witness" gets everything that any copy of the VM prints. Each copy
# continues counting from the same number. So if two of them ever run, even
# for a moment, a number is there twice.
start_controller() {
    for _ in $(seq 50); do
        $vmm controller start --listen 127.0.0.1:$port >/dev/null 2>&1 && break
        sleep 0.1
    done
    cp "$work/controller/lock" "$VMM_FAULT/controller"
}
running_on() { [ "$(state_on "$1" "$2")" = running ]; }
owner_of() {
    A hosts 2>/dev/null | awk -v vm="$1" '$1 ~ /^[AB]$/ {
        for (i = 4; i <= NF; i++) { gsub(",", "", $i)
            if ($i == vm) print $1 } }'
}
problem=
# one_case NUMBER POINT ACTION
one_case() {
    local vm=v$1 point=$2 action=$3 owner victim old lines
    problem=
    rm -f "$VMM_FAULT"/{witness,plan,source,destination}
    on A run --name "$vm" --no-net --kernel $testos --mem 16M \
        --disk "$work/fault.img" --cmd "counter 0 5"
    [ "$code" -eq 0 ] || { problem="cannot start"; return; }
    wait_log A "$vm" "count 3" || { problem="does not count"; return; }
    cp "$work/controller/lock" "$VMM_FAULT/controller"
    echo "$point $action" >"$VMM_FAULT/plan"
    timeout 60 env VMM_HOME="$work/A" $vmm migrate "$vm" --to B \
        >"$work/out" 2>&1 &
    local command=$!
    if [ "$action" = controller ]; then
        # It is away for a moment, then somebody starts it again.
        for _ in $(seq 200); do
            [ -e "$VMM_FAULT/plan" ] || break
            sleep 0.05
        done
        sleep 0.3
        start_controller
    fi
    wait "$command"
    [ $? -eq 124 ] && { problem="the command never ends"; return; }
    [ -e "$VMM_FAULT/plan" ] && { problem="the point was never reached"; return; }
    # Now it must have settled, or do that very soon.
    owner=
    for _ in $(seq 50); do
        owner=$(owner_of "$vm")
        [ -n "$owner" ] && break
        sleep 0.1
    done
    [ -n "$owner" ] || { problem="nobody owns the VM"; return; }
    old=$(other "$owner")
    victim=none
    [ "$action" = source ] && victim=A
    [ "$action" = destination ] && victim=B
    if [ "$victim" = "$owner" ]; then
        # It is lost with its host, but it can be started again, only there.
        for _ in $(seq 50); do
            running_on A "$vm" || running_on B "$vm" || break
            sleep 0.1
        done
        running_on A "$vm" || running_on B "$vm" &&
            { problem="it runs without an owner"; return; }
        lost=$((lost + 1))
        VMM_HOME=$work/$old $vmm start "$vm" >/dev/null 2>&1 &&
            { problem="it starts on the wrong host"; return; }
        cp "$VMM_FAULT/witness" "$work/witness"
        on "$owner" start "$vm"
        [ "$code" -eq 0 ] || { problem="it cannot be started again"; return; }
    else
        for _ in $(seq 100); do
            running_on "$owner" "$vm" && break
            sleep 0.1
        done
        running_on "$owner" "$vm" || { problem="it does not run on $owner"; return; }
        lines=$(log_of "$owner" "$vm" | wc -l)
        for _ in $(seq 100); do
            [ "$(log_of "$owner" "$vm" | wc -l)" -gt $((lines + 3)) ] && break
            sleep 0.05
        done
        [ "$(log_of "$owner" "$vm" | wc -l)" -gt $((lines + 3)) ] ||
            { problem="it does not go on"; return; }
        running_on "$old" "$vm" && { problem="it runs on both hosts"; return; }
        cp "$VMM_FAULT/witness" "$work/witness"
    fi
    # The last line may be unfinished: the VM goes on printing.
    sed '$d' "$work/witness" | sed -n 's/^count //p' >"$work/got"
    seq "$(wc -l <"$work/got")" | cmp -s - "$work/got" ||
        { problem="a number is missing or there twice: $(seq "$(wc -l <"$work/got")" |
            diff - "$work/got" | head -n 5 | tr '\n' ' ')"; return; }
    on "$owner" stop "$vm" --force
    on "$owner" delete "$vm" --yes
}

truncate -s 8M "$work/fault.img"
# From here on, all VMs are started with the broken hypervisor.
on A host stop
on B host stop
on A host start
on B host start
# A timer tick is a short pulse. "pulse" pretends that every line was just in
# the middle of one when the VM was saved. The VM must not sleep forever.
ok=1
at=A
echo pulse >"$VMM_FAULT/lie"
on A run --name pulse --no-net --kernel $testos --mem 16M \
    --disk "$work/fault.img" --cmd "counter 0 5"
wait_log A pulse "count 3" || ok=0
for _ in $(seq 10); do
    [ "$ok" -eq 1 ] && { move pulse --pause 1000 || ok=0; }
    lines=$(log_of "$at" pulse | wc -l)
    for _ in $(seq 60); do
        [ "$(log_of "$at" pulse | wc -l)" -gt $((lines + 3)) ] && break
        sleep 0.05
    done
    [ "$(log_of "$at" pulse | wc -l)" -gt $((lines + 3)) ] || ok=0
done
rm -f "$VMM_FAULT/lie"
if [ "$ok" -eq 1 ]; then
    pass "a VM goes on after 10 moves in the middle of an interrupt"
else
    fail "a VM stops after a move in the middle of an interrupt"
fi
on "$at" stop pulse --force

points="connected arrived prepared first-round paused last-memory before-end
        given-away loaded asking granted running"
cases=0
lost=0
bad=0
for _ in $(seq "${FAULTS:-2}"); do
    for point in $points; do
        for action in source destination cut controller; do
            cases=$((cases + 1))
            one_case $cases $point $action
            if [ -n "$problem" ]; then
                echo "      $action at '$point': $problem"
                bad=$((bad + 1))
                fail "a failure during a migration"
                cat "$work/out"
                break 3
            fi
        done
    done
done
if [ "$bad" -eq 0 ]; then
    pass "$cases failures at 12 points: never two running copies ($lost VMs were lost with their host)"
fi
unset VMM_FAULT
vmm=./vmostafa
