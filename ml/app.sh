#!/bin/bash
# The only program in a VM of the experiment. Linux starts it instead of
# systemd (init=/ml-app.sh ml=APP), so that nothing else runs in the VM.
# Redis saves its data once per second, PostgreSQL after every change, and Nginx
# reads its files from the disk. So a slow disk does not hurt all of them alike.
export PATH=/usr/sbin:/usr/bin:/sbin:/bin HOME=/root
mount -t proc proc /proc 2>/dev/null
mount -t sysfs sys /sys 2>/dev/null
mount -t devtmpfs dev /dev 2>/dev/null
mkdir -p /dev/shm /dev/pts
mount -t tmpfs shm /dev/shm
mount -t tmpfs run /run
mount -t tmpfs tmp /tmp
chmod 1777 /tmp /dev/shm
ln -sf /proc/self/fd /dev/fd 2>/dev/null
ip link set lo up 2>/dev/null
mount -o remount,rw / 2>/dev/null
app=$(sed -n 's/.*ml=\([a-z]*\).*/\1/p' /proc/cmdline)

case $app in
redis)
    mkdir -p /srv/redis
    redis-server --bind 0.0.0.0 --protected-mode no --dir /srv/redis \
        --save "" --appendonly yes --appendfsync everysec \
        --auto-aof-rewrite-percentage 0 --daemonize yes >/dev/null
    for _ in $(seq 600); do redis-cli ping 2>/dev/null | grep -q PONG && break; sleep 0.2; done
    redis-cli ping | grep -q PONG && echo "ml: $app is ready" ;;
nginx)
    mkdir -p /srv/www /run /var/log/nginx /var/lib/nginx
    if [ ! -f /srv/www/big ]; then
        for i in $(seq 0 999); do head -c 16384 /dev/urandom >/srv/www/$i; done
        head -c 2000000 /dev/urandom >/srv/www/big
        chmod -R a+rX /srv/www
        sync
    fi
    # To compress it is work for the processor
    [ -f /srv/www/text ] || seq 100000 120000 >/srv/www/text
    # directio: read from the disk each time, not from memory
    cat >/tmp/nginx.conf <<'X'
worker_processes 2;
events { worker_connections 100; }
http { access_log off; error_log /dev/null; keepalive_requests 100000000;
       keepalive_timeout 1h; directio 512;
       server { listen 80; root /srv/www;
                location = /text { gzip on; gzip_types *; directio off; } } }
X
    nginx -c /tmp/nginx.conf && echo "ml: $app is ready" ;;
postgres)
    version=$(ls /usr/lib/postgresql | tail -n 1)
    bin=/usr/lib/postgresql/$version/bin
    data=/srv/postgres
    mkdir -p /run/postgresql
    chown postgres /run/postgresql
    if [ ! -f $data.complete ]; then         # or it was stopped half way
        rm -rf $data
        mkdir -p $data
        chown postgres $data
        su postgres -c "$bin/initdb -D $data -A trust >/dev/null"
        echo "host all all 0.0.0.0/0 trust" >>$data/pg_hba.conf
        printf "listen_addresses = '*'\nshared_buffers = 64MB\nmax_connections = 40\n" \
            >>$data/postgresql.conf
        sync
        touch $data.complete
    fi
    # Nothing else runs in this VM, so this can only be a leftover.
    rm -f $data/postmaster.pid
    su postgres -c "$bin/pg_ctl -D $data -w -t 300 -l /tmp/postgres.log start >/dev/null"
    su postgres -c "psql -qc 'create table if not exists kv (k int primary key, v int); insert into kv select i, 0 from generate_series(0, 19999) i on conflict do nothing;'"
    [ "$(su postgres -c "psql -qAtc 'select count(*) from kv'")" = 20000 ] &&
        echo "ml: $app is ready" ;;
esac
while :; do sleep 1000; wait; done
