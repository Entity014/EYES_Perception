# Diagnostic, runs on the board: releases the four SPI0 pins (pins 6-9) from SPI, then drives each one high for 4 s,
# one at a time, so the C3 can report which of its pins sees it. Restores SPI at the end.
#   ssh root@172.32.0.93 'sh -s' < pintest.sh        (C3 log: its "pins high of 1000" lines)
. /etc/profile
touch /tmp/linkd.paused; killall linkd 2>/dev/null; sleep 1
for p in 16 17 18 19; do iomux 1 $p 0; done                      # GPIO1_C0..C3 as plain GPIO
for n in 0 1 2 3; do
    g=$((48 + n)); [ -d /sys/class/gpio/gpio$g ] || echo $g > /sys/class/gpio/export
    echo out > /sys/class/gpio/gpio$g/direction; echo 0 > /sys/class/gpio/gpio$g/value
done
sleep 3
for n in 0 1 2 3; do
    g=$((48 + n)); name=$(echo "CS CLK MOSI MISO" | cut -d' ' -f$((n + 1)))
    echo "driving $name (GPIO1_C$n, pin $((6 + n))) high"; echo 1 > /sys/class/gpio/gpio$g/value
    sleep 4; echo 0 > /sys/class/gpio/gpio$g/value; sleep 2
done
for n in 0 1 2 3; do echo $((48 + n)) > /sys/class/gpio/unexport; done
iomux 1 16 4; iomux 1 17 4; iomux 1 18 6; iomux 1 19 6          # back to SPI0 M0
rm -f /tmp/linkd.paused
echo "pins restored"
