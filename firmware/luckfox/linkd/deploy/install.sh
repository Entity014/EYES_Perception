# Installs the files make deploy copied to the board and (re)starts linkd. Same steps as camd's install.sh.
set -e
chmod 755 /usr/bin/linkd.new /usr/bin/linkd-run.new
old=$(pidof linkd || true)
mv /usr/bin/linkd.new /usr/bin/linkd
mv /usr/bin/linkd-run.new /usr/bin/linkd-run     # replaced by rename: init may be running the old wrapper
[ -n "$old" ] && { kill $old 2>/dev/null || true; }
if [ -n "$old" ]; then
    i=0
    while kill -0 $old 2>/dev/null; do
        i=$((i + 1))
        if [ $i -gt 10 ]; then kill -9 $old 2>/dev/null || true; echo "old linkd (pid $old) killed"; break; fi
        sleep 1
    done
fi
if ! grep -q '^::respawn:/usr/bin/linkd-run$' /etc/inittab; then
    cp /etc/inittab /etc/inittab.before-linkd
    [ -z "$(tail -c1 /etc/inittab)" ] || echo >> /etc/inittab
    echo '::respawn:/usr/bin/linkd-run' >> /etc/inittab
    kill -HUP 1
fi
i=0
while :; do
    new=$(pidof linkd || true)
    [ -n "$new" ] && [ "$new" != "$old" ] && break
    i=$((i + 1))
    [ $i -le 15 ] || { echo "linkd did not stay up; see: grep linkd /var/log/messages (is /dev/spidev0.0 there?)"; exit 1; }
    sleep 1
done
echo "linkd running, pid $new"
