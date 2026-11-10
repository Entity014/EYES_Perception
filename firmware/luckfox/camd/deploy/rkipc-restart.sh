# Restart rkipc safely: it rewrites /userdata/rkipc.ini on exit, and udhcpc inherits its sockets
# (keeping :554 bound), so stop both, wait, change files, then start rkipc again.
set -e
. /etc/profile
killall rkipc 2>/dev/null || true
killall udhcpc 2>/dev/null || true
i=0
while pidof rkipc >/dev/null; do
    i=$((i + 1))
    [ $i -le 20 ] || { echo "rkipc did not exit"; exit 1; }
    sleep 1
done
if [ -f /tmp/rkipc.ini.new ]; then
    cp /userdata/rkipc.ini /userdata/rkipc.ini.before-deploy
    mv /tmp/rkipc.ini.new /userdata/rkipc.ini
fi
if [ -f /tmp/RkLunch.sh.new ]; then
    mv /tmp/RkLunch.sh.new /oem/usr/bin/RkLunch.sh
    chmod 755 /oem/usr/bin/RkLunch.sh
fi
cd / && setsid /oem/usr/bin/rkipc -a /oem/usr/share/iqfiles >/tmp/rkipc.log 2>&1 </dev/null &
sleep 2
pidof rkipc >/dev/null && echo "rkipc running, pid $(pidof rkipc)"
