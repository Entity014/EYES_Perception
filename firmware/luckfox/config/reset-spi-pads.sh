# Runs on the board. Sends the four SPI0 pads (pins 6-9, GPIO1_C0..C3) through plain GPIO and back to SPI.
# Found on 2026-12-04: after a boot the pads of CLK and MOSI stay silent (the C3 sees SCK stuck high) although the
# mux registers read correctly; one round trip through GPIO makes the link work. linkd-run calls this once per boot.
. /etc/profile
for p in 16 17 18 19; do iomux 1 $p 0; done
for g in 48 49 50 51; do
    [ -d /sys/class/gpio/gpio$g ] || echo $g > /sys/class/gpio/export
    echo in > /sys/class/gpio/gpio$g/direction
done
sleep 1
for g in 48 49 50 51; do echo $g > /sys/class/gpio/unexport; done
iomux 1 16 4; iomux 1 17 4; iomux 1 18 6; iomux 1 19 6
