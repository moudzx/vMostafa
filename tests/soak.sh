#!/bin/bash
# T2.9: eight VMs with different kinds of work, for a long time.
# Run it with: make soak MINUTES=60
#
# Every VM checks its own data. Meanwhile, this script checks that each VM
# still makes progress, and that no hypervisor process needs more and more
# memory or files.
#   VMS="web files"   run only some of the VMs below
cd "$(dirname "$0")/.." || exit 1
PATH=$PATH:/usr/sbin:/sbin
minutes=${MINUTES:-60}
# Growth counts only after the first sixth of the time: at the beginning,
# every program still asks for memory that it then keeps.
warm=$((minutes * 60 / 6))

mkdir -p build
work=$(mktemp -d "$PWD/build/soak.XXXXXX") || exit 1
export VMM_HOME=$work/vms
names=${VMS:-memory disk cpu server client files web pausing}
has() { case " $names " in *" $1 "*) true ;; *) false ;; esac; }
cleanup() {
    for vm in $names; do
        ./vmostafa stop "$vm" --force >/dev/null 2>&1
    done
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 1' INT TERM
failed=0
complain() { echo "FAIL  $1"; failed=1; }

# --- The work --------------------------------------------------------------

mkdir "$work/files"
cp build/netcheck "$work/files/"
echo "/disk/netcheck server 5000" >"$work/files/server.sh"
cat >"$work/files/client.sh" <<'X'
server=$(sed 's/.*server=\([0-9.]*\).*/\1/' /proc/cmdline)
while /disk/netcheck tcp "$server" 5000 200 &&
      /disk/netcheck udp "$server" 5000 2000; do echo "progress"; done
echo "WRONG: the network check failed"
X
cat >"$work/files/files.sh" <<'X'
n=0
while :; do
    n=$((n + 1))
    head -c 30000000 /dev/urandom >/disk/new && md5sum /disk/new >/disk/sum
    sync && mv /disk/new /disk/file.$((n % 4)) || break
    echo 3 >/proc/sys/vm/drop_caches                 # really read the disk
    [ "$(md5sum </disk/file.$((n % 4)))" = "$(sed 's/ .*/  -/' /disk/sum)" ] || break
    echo "progress"
    sleep 1
done
echo "WRONG: a file was damaged"
X
cat >"$work/files/web.sh" <<'X'
mkdir /www && head -c 300000 /dev/urandom >/www/data
md5sum /www/data | sed 's/ .*//' >/www/sum
httpd -h /www && echo "progress"
while :; do sleep 1000; done
X
truncate -s 32M "$work/tools.img"
mkfs.ext4 -q -F -d "$work/files" "$work/tools.img"
truncate -s 400M "$work/files.img"
mkfs.ext4 -q -F -d "$work/files" "$work/files.img"
truncate -s 256M "$work/raw.img"

start() { ./vmostafa run --name "$@" >/dev/null || { complain "cannot start $1"; exit 1; }; }
testos="--no-net --kernel build/testos.bin"
address() { ./vmostafa show "$1" --json | sed -n 's/.*"address": "\([^"]*\)".*/\1/p'; }
for vm in $names; do
    case $vm in
    memory)  start memory $testos --mem 256M \
                 --cmd "memcheck 128 200 $((minutes * 60 + 600))" ;;
    disk)    start disk $testos --disk "$work/raw.img" \
                 --cmd "io_verify 128 100000000" ;;
    cpu)     start cpu $testos --cpu 30 --cmd "cpu_burn $((minutes * 60 + 600))" ;;
    server)  start server --disk "$work/tools.img,ro" \
                 --cmd vmm.run=/disk/server.sh ;;
    client)  start client --disk "$work/tools.img,ro" \
                 --cmd "vmm.run=/disk/client.sh server=$(address server)" ;;
    files)   start files --disk "$work/files.img" --cmd vmm.run=/disk/files.sh ;;
    web)     start web --disk "$work/tools.img,ro" --cmd vmm.run=/disk/web.sh
             website=http://$(address web) ;;
    pausing) start pausing $testos --cmd "counter 0 100" ;;
    esac
done

# --- Watching --------------------------------------------------------------

value() { ./vmostafa show "$1" --json | tr ',' '\n' | sed -n "s/.*\"$2\": \([0-9]*\).*/\1/p"; }

# Memory of the process in KB, without the memory of the guest. That is the
# largest block by far, so leave out the largest.
own_memory() {
    awk '/^Size:/ { size = $2 } /^Rss:/ { sum += $2
         if (size > most) { most = size; guest = $2 } }
         END { print sum - guest }' "/proc/$1/smaps"
}
declare -A pid first_memory first_files most_memory last
# A number that must grow while the VM works
progress() {
    case $1 in
    memory | cpu) value "$1" cpu_ms ;;
    disk)         value disk disk_written_bytes ;;
    pausing)      ./vmostafa log pausing | grep -c '^count' ;;
    server)       value server net_received_bytes ;;
    *)            ./vmostafa log "$1" | grep -c '^progress' ;;
    esac
}
for vm in $names; do
    pid[$vm]=$(value "$vm" pid)
    last[$vm]=-1
done
echo "$(echo $names | wc -w) VMs are running. This takes $minutes minutes."

start_time=$SECONDS
end=$((SECONDS + minutes * 60))
next=$((SECONDS + 60))
measured=0
requests=0
pauses=0
while [ $SECONDS -lt "$end" ] && [ "$failed" = 0 ]; do
    if has pausing; then
        ./vmostafa pause pausing >/dev/null
        sleep 0.3
        ./vmostafa resume pausing >/dev/null || complain "cannot resume a VM"
        pauses=$((pauses + 1))
    fi
    if has web && { [ "$requests" -gt 0 ] || ./vmostafa log web | grep -q progress; }; then
        want=$(curl -s -m 20 --noproxy '*' "$website/sum")
        have=$(curl -s -m 20 --noproxy '*' "$website/data" | md5sum)
        [ -n "$want" ] && [ "$want" = "${have%% *}" ] ||
            complain "the website sent wrong data after $requests requests"
        requests=$((requests + 1))
    fi
    sleep 1
    if [ "$measured" = 0 ] && [ $((SECONDS - start_time)) -ge "$warm" ]; then
        measured=1
        for vm in $names; do
            first_memory[$vm]=$(own_memory "${pid[$vm]}")
            first_files[$vm]=$(ls "/proc/${pid[$vm]}/fd" | wc -l)
            most_memory[$vm]=0
        done
    fi
    [ $SECONDS -ge "$next" ] || continue
    next=$((SECONDS + 60))
    for vm in $names; do
        now=$(progress "$vm")
        if [ -z "$now" ] || [ "$now" -le "${last[$vm]}" ]; then
            # The website is only used from here, so it has no counter.
            [ "$vm" = web ] || complain "'$vm' made no progress for a minute"
        fi
        last[$vm]=${now:-0}
        ./vmostafa log "$vm" | grep -E "WRONG|PANIC|FAILED|Oops|BUG:" &&
            complain "'$vm' found an error"
        kill -0 "${pid[$vm]}" 2>/dev/null || complain "'$vm' has stopped"
    done
    [ $(((SECONDS - start_time) / 60 % 10)) = 0 ] &&
        echo "      $(((SECONDS - start_time) / 60)) minutes, no problem so far"
done

# --- The result ------------------------------------------------------------

if [ "$failed" = 0 ]; then
    echo "PASS  $(echo $names | wc -w) VMs worked for $minutes minutes without an error"
    echo "INFO  $requests downloads checked, $pauses pauses"
    has server &&
        echo "INFO  $(($(value server net_received_bytes) >> 20)) MB between two VMs"
    for vm in $names; do
        before=${first_memory[$vm]}
        now=$(own_memory "${pid[$vm]}")
        files=$(ls "/proc/${pid[$vm]}/fd" | wc -l)
        printf 'INFO  %-8s %5d KB of its own memory at first, %5d KB now\n' \
            "$vm" "$before" "$now"
        # 1%, but at least 64 KB: memory comes in pages of 4 KB
        allowed=$((before / 100 > 64 ? before / 100 : 64))
        [ $((now - before)) -le "$allowed" ] ||
            complain "'$vm' needs more and more memory"
        [ "$files" -le "${first_files[$vm]}" ] ||
            complain "'$vm' opens more and more files"
        [ "$now" -le 15360 ] || complain "'$vm' needs more than 15 MB"
    done
    [ "$failed" = 0 ] && echo "PASS  no process grew during the last $((minutes * 5 / 6)) minutes"
else
    for vm in $names; do
        echo "--- $vm"
        ./vmostafa log "$vm" | tail -n 8
        cat "$VMM_HOME/$vm/messages.log"
    done
fi
exit "$failed"
