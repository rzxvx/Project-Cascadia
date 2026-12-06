#!/bin/sh
# The battery over time, for the USB-host power numbers
# (docs/research/p105-usb-host.md).  On the iPad:
#
#   sh drain-log.sh LABEL [SECONDS] [INTERVAL]   > /root/drain-LABEL.txt
#
# One line every INTERVAL seconds (default 10) for SECONDS (default 600):
# time, charge %, voltage mV, current mA (negative: draining), the backlight,
# the port's role and whether the PMU sees VBUS (status 0x0a bit 6).  The last line is the mean
# current and the runtime a full battery gives at it.
LABEL=${1:-run}; DUR=${2:-600}; STEP=${3:-10}
B=/sys/class/power_supply/battery
BL=$(ls -d /sys/class/backlight/* 2>/dev/null | head -1)
role=$(cat /sys/bus/platform/devices/*.phy/otg_role 2>/dev/null)
full=$(cat $B/charge_full 2>/dev/null || echo 0)
echo "# $LABEL  $(date)  role=${role:-device}  charge_full=${full}uAh  backlight=$(cat $BL/brightness 2>/dev/null)"
echo "# t_s pct mV mA bl vbus"
t=0; sum=0; n=0
while [ $t -le "$DUR" ]; do
    mA=$(( $(cat $B/current_now) / 1000 ))
    echo "$t $(cat $B/capacity) $(( $(cat $B/voltage_now) / 1000 )) $mA $(cat $BL/brightness 2>/dev/null) $(( ($(i2cget -f -y 0 0x3c 0x0a 2>/dev/null || echo 0) >> 6) & 1 ))"
    sum=$((sum + mA)); n=$((n + 1))
    sleep "$STEP"; t=$((t + STEP))
done
mean=$((sum / n))
if [ "$mean" -lt 0 ] && [ "$full" -gt 0 ]; then
    # charge_full is in uAh: hours = uAh / 1000 / mA
    mins=$(( full * 60 / 1000 / (-mean) ))
    echo "# mean ${mean} mA over $n samples: a full battery lasts $((mins / 60)) h $((mins % 60)) min at this draw"
else
    echo "# mean ${mean} mA over $n samples"
fi
