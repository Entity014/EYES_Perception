# Installs the files make deploy copied to the board and (re)starts camd. Stops a recording in progress.
set -e
chmod 755 /usr/bin/camd.new /usr/bin/camd-run.new
old=$(pidof camd || true)
mv /usr/bin/camd.new /usr/bin/camd
mv /usr/bin/camd-run.new /usr/bin/camd-run       # replaced by rename: init may be running the old wrapper
[ -n "$old" ] && { kill $old 2>/dev/null || true; }   # SIGTERM: camd closes the current part cleanly
if [ -n "$old" ]; then
    i=0
    while kill -0 $old 2>/dev/null; do
        i=$((i + 1))
        if [ $i -gt 10 ]; then
            kill -9 $old 2>/dev/null || true
            echo "old camd (pid $old) did not exit in 10 s; killed it"
            break
        fi
        sleep 1
    done
fi
if ! grep -q '^::respawn:/usr/bin/camd-run$' /etc/inittab; then
    cp /etc/inittab /etc/inittab.before-camd
    [ -z "$(tail -c1 /etc/inittab)" ] || echo >> /etc/inittab
    echo '::respawn:/usr/bin/camd-run' >> /etc/inittab
    kill -HUP 1                                  # BusyBox init re-reads inittab and starts new entries
fi
i=0
while :; do
    new=$(pidof camd || true)
    [ -n "$new" ] && [ "$new" != "$old" ] && break
    i=$((i + 1))
    [ $i -le 15 ] || { echo "camd did not start; see /var/log/messages"; exit 1; }
    sleep 1
done
echo "camd running, pid $new"
