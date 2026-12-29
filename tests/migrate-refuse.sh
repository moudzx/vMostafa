# Eight unsuitable destinations. tests/m7.sh reads this file.
#
# Host C sees another content of the folder "shared". That needs a mount
# namespace, which some systems allow only for root. Then the two tests about
# disks are left out.
mkdir -p "$work/shared" "$work/fault"
truncate -s 8M "$work/shared/own.img"
export VMM_FAULT=$work/fault
VMM=build/faults/vmostafa
vmm=$VMM
on B stop idle --force
on A run --name guest --no-net --kernel $testos --mem 16M \
    --disk "$work/shared/own.img" --cmd "counter 0 20"
wait_log A guest "count 3"
refused=0
expected=0
# unsuitable HOST TEXT: moving must fail, for this reason, and the VM goes on
unsuitable() {
    expected=$((expected + 1))
    on A migrate guest --to "$1"
    local lines
    lines=$(log_of A guest | wc -l)
    sleep 0.3
    if [ "$code" -ne 0 ] && grep -q -- "$2" "$work/out" &&
        [ "$(state_on A guest)" = running ] &&
        [ "$(log_of A guest | wc -l)" -gt "$lines" ]; then
        refused=$((refused + 1))
    else
        echo "      $1, '$2': exit code $code, $(cat "$work/out")"
    fi
}
# C start OPTIONS...: another host
C() { VMM_HOME=$work/C $vmm "$@" >"$work/c.out" 2>&1; }
unsuitable nowhere "no host with this name"
unsuitable A "on this host already"
C host start --name C --controller 127.0.0.1:$port --mem 16M
C run --name filler --no-net --kernel $testos --mem 16M --cmd "counter 0 1000"
unsuitable C "not have enough memory"
C stop filler --force
C host stop
unsuitable C "offline"
echo cpu >"$work/fault/lie"
unsuitable B "lacks features"
echo version >"$work/fault/lie"
unsuitable B "another version"
rm -f "$work/fault/lie"
if unshare -rm true 2>/dev/null; then
    wrap="unshare -rm"
elif [ "$(id -u)" -eq 0 ]; then
    wrap="unshare -m"
else
    wrap=
    echo "INFO  two tests of unsuitable disks need more rights, left out"
fi
for size in ${wrap:+none 4M}; do
    VMM_HOME=$work/C $wrap sh -c "mount -t tmpfs none '$work/shared' &&
        { [ $size = none ] || truncate -s $size '$work/shared/own.img'; } &&
        exec $vmm host run" >"$work/c.out" 2>&1 &
    service=$!
    for _ in $(seq 100); do
        A hosts | grep -q "^C .*online" && break
        sleep 0.1
    done
    [ $size = none ] && text="cannot use a disk" || text="another size"
    unsuitable C "$text"
    kill "$service"
    wait "$service" 2>/dev/null
done
if [ "$refused" -eq "$expected" ]; then
    pass "$refused unsuitable hosts refused, and the VM goes on"
else
    fail "an unsuitable host"
fi
on A stop guest --force
