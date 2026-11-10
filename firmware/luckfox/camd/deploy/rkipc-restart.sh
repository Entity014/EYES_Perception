# Restart rkipc safely: it rewrites /userdata/rkipc.ini on exit, and udhcpc inherits its sockets
# (keeping :554 bound), so stop both, wait, change files, then start rkipc again.
# The /tmp/*.new files are applied only with the argument "apply" (sh -s apply).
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
set +e            # from here rkipc must be started whatever fails
rc=0
if [ "$1" = apply ]; then
    if [ -f /tmp/rkipc.ini.new ]; then
        cp /userdata/rkipc.ini /userdata/rkipc.ini.before-deploy || { echo "rkipc.ini backup failed"; rc=1; }
        mv /tmp/rkipc.ini.new /userdata/rkipc.ini || { echo "rkipc.ini move failed"; rc=1; }
    fi
    if [ -f /tmp/RkLunch.sh.new ]; then
        mv /tmp/RkLunch.sh.new /oem/usr/bin/RkLunch.sh || { echo "RkLunch.sh move failed"; rc=1; }
        chmod 755 /oem/usr/bin/RkLunch.sh || { echo "RkLunch.sh chmod failed"; rc=1; }
    fi
fi
cd / || { echo "cd / failed"; rc=1; }
setsid /oem/usr/bin/rkipc -a /oem/usr/share/iqfiles >/tmp/rkipc.log 2>&1 </dev/null &
sleep 2
pidof rkipc >/dev/null && echo "rkipc running, pid $(pidof rkipc)" || { echo "rkipc did not start; see /tmp/rkipc.log"; rc=1; }
exit $rc
