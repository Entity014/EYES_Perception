# Installs the files make deploy copied to the board and (re)starts camd. Stops a recording in progress.
set -e
chmod 755 /usr/bin/camd.new /usr/bin/camd-run
old=$(pidof camd || true)
mv /usr/bin/camd.new /usr/bin/camd
[ -n "$old" ] && kill $old                       # SIGTERM: camd closes the current part cleanly
if ! grep -q '^::respawn:/usr/bin/camd-run$' /etc/inittab; then
    cp /etc/inittab /etc/inittab.before-camd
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
