#!/bin/sh
# A read-only snapshot of the P105 battery gauge and PMU charger.
set -eu
sysfs=/sys
if [ "$#" -ne 0 ]; then
    if [ "$#" -ne 2 ] || [ "$1" != "--sysfs" ] || [ -z "$2" ]; then
        echo "Usage: sh charge-report.sh [--sysfs SYSFS_ROOT]" >&2
        exit 64
    fi
    sysfs=$2
fi
# The RAM environment may have only the BusyBox binary and no applet symlinks.
if [ -x /bin/busybox ]; then
    set -- /bin/busybox
else
    set --
fi
timestamp=$("$@" date -u '+%Y-%m-%dT%H:%M:%SZ')
LC_ALL=C CHARGE_SYSFS=$sysfs "$@" awk -v stamp="$timestamp" '
# Emit one row even when a driver returns no data. Only emit validated values.
function field(name, path, pattern, min, max,    value, extra, rc, state) {
    path = ENVIRON["CHARGE_SYSFS"] "/" path
    rc = (getline value < path)
    if (rc < 0) state = "unavailable"
    else if (rc == 0 || value !~ pattern) state = "invalid"
    else if (min != "" && value+0 < min+0) state = "invalid"
    else if (max != "" && value+0 > max+0) state = "invalid"
    else {
        rc = (getline extra < path)
        state = rc < 0 ? "unavailable" : (rc > 0 ? "invalid" : "read")
    }
    close(path)
    if (state != "read") {
        incomplete = 1
        value = "-"
    }
    printf "%s\t%s\t%s\n", name, state, value
    return value
}
function supply(name, pattern, min, max) {
    return field(name, "class/power_supply/" name, pattern, min, max)
}
BEGIN {
    print "attribute\tread_state\tvalue"
    print "sample_start_utc\tread\t" stamp
    field("charger/armed", "module/apple_pmu_charger/parameters/armed", "^[YN]$")
    integer = "^(0|-?[1-9][0-9]*)$"
    if (supply("apple-pmu-usb/type", "^USB$") == "USB") {
        supply("apple-pmu-usb/online", "^[01]$")
        supply("apple-pmu-usb/input_current_limit", integer, "100000", "2100000")
    }
    if (supply("battery/type", "^Battery$") != "Battery") exit 2
    if (supply("battery/present", "^[01]$") != "1") exit 2
    supply("battery/status", "^(Charging|Discharging|Not charging|Full|Unknown)$")
    supply("battery/capacity", integer, "0", "100")
    # P105 gauge encodings, in power_supply units. Exclude all-ones
    # readings for the two unsigned voltage and temperature registers.
    supply("battery/voltage_now", integer, "1", "65534000")
    supply("battery/current_now", integer, "-32768000", "32767000")
    supply("battery/temp", integer, "-2731", "62803")
    exit (incomplete ? 2 : 0)
}'
