#!/usr/bin/env bash
#
# Bring up this side of the USB link: give the gadget's network interface
# 10.55.0.1/24, then wait until the device answers on 10.55.0.2.
#
#   ./cascadia a5 link                  wait up to 180 s, configure, ping
#   LINK_WAIT=600 ./cascadia a5 link
#
# ./cascadia a5 flash runs this by itself once the loader is sent; it is its own
# command for the times the device was booted some other way, or rebooted.
#
# Why it cannot be a one-time setting: the address is not remembered.  The
# interface is created when the device enumerates and destroyed when it goes
# away -- and one boot makes it go away twice, when iBEC hands over and again
# when /init forces a clean re-enumeration -- so an address set by hand is
# usually gone before the boot even finishes.  Without it, packets for
# 10.55.0.2 follow the default route out to the internet and ssh just hangs,
# with no error to say why.
#
# Timing matters for more than ssh.  Stage 1 mounts the NFS root from
# 10.55.0.1 right after it brings usb0 up, and mount.nfs keeps retrying for
# about two minutes before stage 1 gives up and stays on the RAM root.  So this
# has to run while the device boots, not after -- which is why flash calls it
# straight after the upload rather than leaving it as a step to remember.
#
# The interface is found by the MAC pinned in the bootargs (g_cdc.host_addr),
# which is the same on macOS and on Linux, rather than by a name only macOS
# knows.  The Linux branch has not met real hardware yet.
set -euo pipefail

ROOT="${CASCADIA_DEVICE_ROOT:-$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)}"
IP_HOST="${IP_HOST:-10.55.0.1}"
IP_DEV="${IP_DEV:-10.55.0.2}"
LINK_WAIT="${LINK_WAIT:-180}"

# One source of truth for the MAC: the bootargs the device actually boots with.
MAC=$(LC_ALL=C grep -o 'g_cdc.host_addr=[0-9A-Fa-f:]*' "$ROOT/dts/${BOARD:-p105}ap.dts" 2>/dev/null \
      | head -1 | cut -d= -f2 | tr 'A-F' 'a-f' || true)
MAC="${MAC:-02:10:5a:05:00:01}"

OS=$(uname -s)
case "$OS" in
    Darwin|Linux) ;;
    *) echo "error: no host-side link setup for $OS" >&2; exit 1 ;;
esac

find_if() {
    local i=""
    if [ "$OS" = Darwin ]; then
        i=$(ifconfig -a 2>/dev/null | awk -v mac="$MAC" '
            /^[a-z]/                             { iface = $1; sub(/:$/, "", iface) }
            $1 == "ether" && tolower($2) == mac  { print iface; exit }')
        # Fallback: the hardware port macOS names after g_cdc's DRIVER_DESC,
        # which is what mac-share-internet.sh matches on.
        if [ -z "$i" ]; then
            i=$(networksetup -listallhardwareports 2>/dev/null \
                | awk '/Hardware Port: CDC Composite Gadget/{getline; print $2; exit}')
        fi
        if [ -n "$i" ]; then echo "$i"; fi
    else
        for n in /sys/class/net/*; do
            if [ "$(cat "$n/address" 2>/dev/null)" = "$MAC" ]; then
                basename "$n"; return 0
            fi
        done
    fi
    return 0
}

same_gadget() {
    [ "$OS" = Darwin ] || [ "$(cat "/sys/class/net/$1/address" 2>/dev/null)" = "$MAC" ]
}

has_ip() {
    if [ "$OS" = Darwin ]; then
        ifconfig "$1" 2>/dev/null | grep -q "inet $IP_HOST "
    else
        same_gadget "$1" && ip -4 addr show dev "$1" 2>/dev/null |
            awk -v want="$IP_HOST/24" '$1 == "inet" && $2 == want { found=1 } END { exit !found }'
    fi
}

# NetworkManager takes any new Ethernet device for itself: it runs DHCP on it,
# gives up after 45 s, deactivates it -- and an address set by hand goes with
# it.  On Ubuntu that landed in the middle of the boot: the NFS mount stalled
# with "server 10.55.0.1 not responding", ssh hung, then "No route to host".
# Marking the one interface unmanaged raced NM's own teardown and could lose.
# So NM is told about the link instead: one profile, cascadia-usb, bound to
# the gadget's MAC, 10.55.0.1/24, never a default route, no IPv6.  NM then puts
# the address on by itself every time the interface appears -- including the
# re-enumerations after this script has exited. Made once and kept. If a
# profile by that name already exists, check its UUID and settings first.
NM_PROFILE=cascadia-usb
nm_running() {
    command -v nmcli >/dev/null 2>&1 && LC_ALL=C nmcli -t -f RUNNING general 2>/dev/null | grep -qx running
}

# Names need not be unique. Never activate or edit a profile belonging to
# another board, or mistake a failed lookup for permission to create one.
nm_ids() {
    nmcli -t -f NAME,UUID connection show 2>/dev/null |
        awk -F: -v name="$NM_PROFILE" '$1 == name && NF == 2 { print $2 }'
}
warned=0
nm_added=0
nm_assign() {
    local id settings
    id=$(nm_ids) || return 1
    # After a successful privileged add, the unprivileged list might still
    # be empty. Recheck on each reconnect but never add twice in one run.
    if [ -z "$id" ] && [ "$nm_added" = 0 ]; then
        echo "    NetworkManager: adding connection '$NM_PROFILE' ($MAC -> $IP_HOST/24, no default route)"
        sudo nmcli connection add type ethernet con-name "$NM_PROFILE" ifname '*' \
            ethernet.mac-address "$MAC" ipv4.method manual ipv4.addresses "$IP_HOST/24" \
            ipv4.never-default yes ipv6.method ignore \
            connection.autoconnect yes connection.autoconnect-priority 100 >/dev/null || return 1
        nm_added=1
        id=$(nm_ids) || return 1
    fi
    if [[ ! "$id" =~ ^[0-9A-Fa-f-]{36}$ ]] ||
       ! settings=$(LC_ALL=C nmcli -e no -g 802-3-ethernet.mac-address,ipv4.method,ipv4.addresses,ipv4.never-default,ipv6.method \
           connection show uuid "$id" 2>/dev/null | tr 'A-F' 'a-f') ||
       [ "$settings" != "$(printf '%s\n' "$MAC" manual "$IP_HOST/24" yes ignore)" ]; then
        if [ "$warned" = 0 ]; then
            echo "    NetworkManager: '$NM_PROFILE' is ambiguous or does not match $MAC and $IP_HOST/24." >&2
            echo "    Leaving the profile alone. Trying a temporary address on $1." >&2
            warned=1
        fi
        return 1
    fi
    # An older version of this script marked the interface unmanaged; undo
    # that, then hand it the profile instead of whatever NM had started.
    same_gadget "$1" || return 1
    sudo nmcli device set "$1" managed yes 2>/dev/null || true
    same_gadget "$1" || return 1
    sudo nmcli --wait 5 connection up uuid "$id" ifname "$1" >/dev/null
}

assign() {
    if [ "$OS" = Darwin ]; then
        sudo ifconfig "$1" "$IP_HOST" netmask 255.255.255.0 up
    elif nm_running && nm_assign "$1" && has_ip "$1"; then
        :
    else
        same_gadget "$1" || return 1
        sudo ip addr replace "$IP_HOST/24" dev "$1" || return 1
        same_gadget "$1" || return 1
        sudo ip link set "$1" up
    fi
}

ensure_ip() {
    has_ip "$1" && return 0
    # A successful command is no guarantee that this is still the same link.
    assign "$1" || return 1
    has_ip "$1" || return 1
    echo "    $1 = $IP_HOST/24"
}

answers() {
    if [ "$OS" = Darwin ]; then
        ping -c 1 -t 1 "$IP_DEV" >/dev/null 2>&1 && has_ip "$1"
    else
        # Re-enumeration can restore the same name, MAC and IP. A reply
        # from the old interface says nothing about the replacement.
        local index
        index=$(cat "/sys/class/net/$1/ifindex" 2>/dev/null) || return 1
        ping -I "$1" -c 1 -W 1 "$IP_DEV" >/dev/null 2>&1 && has_ip "$1" &&
            [ "$index" = "$(cat "/sys/class/net/$1/ifindex" 2>/dev/null)" ]
    fi
}

echo "==> link: waiting up to ${LINK_WAIT}s for the device (host side MAC $MAC)"
deadline=$(( $(date +%s) + LINK_WAIT ))
last=""
while [ "$(date +%s)" -lt "$deadline" ]; do
    IF=$(find_if)
    if [ -n "$IF" ]; then
        if [ "$IF" != "$last" ]; then echo "    interface $IF is here"; last="$IF"; fi
        # Checked on every pass, not once: each re-enumeration recreates the
        # interface, and the address goes with it.
        # Not fatal: the interface can vanish between finding it and
        # configuring it, which is exactly the re-enumeration being waited out.
        if ensure_ip "$IF" && answers "$IF"; then
            echo "==> link: $IP_DEV answers"
            # Plain ssh: the host key is baked into the image now and stays put
            # across boots, so there is nothing to switch checking off for.
            echo "    ssh root@$IP_DEV"
            exit 0
        fi
    fi
    sleep 1
done

IF=$(find_if)
if [ -z "$IF" ] && [ -z "$last" ]; then
    echo "error: no interface with MAC $MAC appeared in ${LINK_WAIT}s --" >&2
    echo "       the gadget never enumerated as a network device." >&2
elif [ -z "$IF" ]; then
    echo "error: the USB network interface disappeared (last seen as $last)." >&2
elif [ -z "$last" ]; then
    echo "error: $IF appeared just as the wait expired. Retry the link." >&2
elif [ "$IF" != "$last" ]; then
    echo "error: the USB network interface changed from $last to $IF at timeout. Retry the link." >&2
elif ! has_ip "$IF"; then
    echo "error: could not confirm $IP_HOST/24 on $IF. Check the USB link and address settings." >&2
else
    echo "error: $last has $IP_HOST, but $IP_DEV never answered." >&2
fi
echo "       The ACM console needs no address at all:" >&2
echo "         ls /dev/cu.usbmodem* /dev/ttyACM* 2>/dev/null;  screen <that> 115200" >&2
echo "       and from there:  ip addr show usb0;  dmesg | grep -i ${BOARD:-p105}:" >&2
exit 1
