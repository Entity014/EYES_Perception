# Diagnostic, runs on the board with the C3 running the `pintest` firmware: frees the four SPI0 pins (6-9) from SPI,
# reads them as plain GPIO inputs for 40 s (4 samples per second) and restores SPI afterwards.
# Columns: time, CS(pin6, expect 4 s pulse), CLK(pin7, 1 s), MOSI(pin8, 3 s), MISO(pin9, 2 s).
#   ssh root@172.32.0.93 'sh -s' < pintest_read.sh
. /etc/profile
touch /tmp/linkd.paused; killall linkd 2>/dev/null; sleep 1
for p in 16 17 18 19; do iomux 1 $p 0; done
for g in 48 49 50 51; do [ -d /sys/class/gpio/gpio$g ] || echo $g > /sys/class/gpio/export; echo in > /sys/class/gpio/gpio$g/direction; done
i=0
while [ $i -lt 160 ]; do
    echo "$i $(cat /sys/class/gpio/gpio48/value) $(cat /sys/class/gpio/gpio49/value) $(cat /sys/class/gpio/gpio50/value) $(cat /sys/class/gpio/gpio51/value)"
    i=$((i + 1)); usleep 250000 2>/dev/null || sleep 1
done
for g in 48 49 50 51; do echo $g > /sys/class/gpio/unexport; done
iomux 1 16 4; iomux 1 17 4; iomux 1 18 6; iomux 1 19 6
rm -f /tmp/linkd.paused
echo "pins restored"
