# Runs on the board: enables SPI0 on mux group M0 (pins 6-9: CS0, CLK, MOSI, MISO) and /dev/spidev0.0.
# The image's own tool does the work: luckfox-config reads /etc/luckfox.cfg at boot (S99luckfoxconfigload),
# builds a device-tree overlay for spi@ff500000 and its spidev@0, and switches the pins from PWM to SPI.
# Safe to run again. To undo: set SPI0_M0_STATUS=0 in /etc/luckfox.cfg and run `luckfox-config load`.
#   ssh root@172.32.0.93 'sh -s' < enable-spi.sh
. /etc/profile
CFG=/etc/luckfox.cfg
touch "$CFG"
for kv in SPI0_M0_STATUS=1 SPI0_M0_CS_ENABLE=1 SPI0_M0_MISO_ENABLE=1 SPI0_M0_SPEED=20000000; do
    k=${kv%%=*}
    if grep -q "^$k=" "$CFG"; then sed -i "s/^$k=.*/$kv/" "$CFG"; else echo "$kv" >> "$CFG"; fi
done
luckfox-config load
sleep 1
if [ -e /dev/spidev0.0 ]; then
    echo "spi: /dev/spidev0.0 is there"
    ls -l /dev/spidev0.0
else
    echo "spi: /dev/spidev0.0 did not appear. Try a reboot; check: luckfox-config show, dmesg | grep -i spi"
    exit 1
fi
