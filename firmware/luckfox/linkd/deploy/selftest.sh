# Runs linkd --selftest for 10 s with the daemon paused (the SPI device has one user at a time).
touch /tmp/linkd.paused
killall linkd 2>/dev/null
sleep 1
/usr/bin/linkd --selftest 10
rc=$?
rm -f /tmp/linkd.paused
exit $rc
