# Sourced by ./cascadia a5 install and uninstall: the NAND install's steps
# (disk=nand).  Uses the cascadia script's say/note/fail/ask/isub/find_ipsw.
#
# The Linux volume is made by tools/nand-volume/nand-volume.sh, a step at a time
# with a reboot between most of them; these functions look at where the iPad is
# (iOS or Linux) and at nand-volume's state, run the next step, and boot the
# iPad where the step after it needs it.  Every write still asks first.

NVS="$ROOT/build/nand-volume"
NV() { IMAGE="$IMAGE" bash "$ROOT/tools/nand-volume/nand-volume.sh" "$@"; }
nv_st() { sed -n "s/^$1=//p" "$NVS/state" 2>/dev/null | tail -1; }
# sha1sum where there is one (a minimal Fedora has no perl, so no shasum)
nv_sha1() { if command -v sha1sum >/dev/null 2>&1; then sha1sum "$1"; else shasum "$1"; fi | cut -c1-40; }
nv_plan_sha() { [ -f "$NVS/plan.bin" ] && nv_sha1 "$NVS/plan.bin"; }
nv_header_done() { [ -n "$(nv_plan_sha)" ] && [ "$(nv_st header_written)" = "$(nv_plan_sha)" ]; }
nv_filled() { [ "$(nv_st flow)" = done-create ] && [ -n "$(nv_st filled)" ] && [ "$(nv_st filled)" = "$(nv_plan_sha)" ]; }

# Only the last failed probe needs a hint. Avoid printing raw SSH diagnostics
# which may include local paths and text supplied by the peer.
lx_probe() { ssh -o ConnectTimeout=4 -o BatchMode=yes root@10.55.0.2 true </dev/null; }
lx_up() {
    local msg
    if [ "${1:-}" != explain ]; then
        lx_probe >/dev/null 2>&1
        return
    fi
    if msg=$(LC_ALL=C lx_probe 2>&1 >/dev/null); then
        return 0
    fi
    case "$msg" in
        *'REMOTE HOST IDENTIFICATION HAS CHANGED'*)
            note "SSH reports a changed host key.  Stop and verify the attached iPad and the fingerprint from this build." ;;
        *'Host key verification failed'*|*'host key is known for'*)
            note "SSH could not verify the host key.  Compare the fingerprint with the host key printed at step 5 before trusting it." ;;
        *'UNPROTECTED PRIVATE KEY FILE'*|*'signing failed'*)
            note "SSH could not use the local key.  Check key permissions and the SSH agent on this computer." ;;
        *'Permission denied ('*|*'Too many authentication failures'*)
            note "SSH answered but login failed.  Check that your SSH client offers a key added to the image at step 5." ;;
        *'Connection refused'*)
            note "The USB address refused SSH.  Check that the iPad is on the Linux screen and its SSH service is running." ;;
        *'No route to host'*|*'Network is unreachable'*|*'Connection timed out'*|*'Operation timed out'*)
            note "SSH could not reach the iPad.  Check the cable and the USB network link." ;;
        *)
            note "The SSH session failed.  Check the Linux screen and this computer's SSH settings." ;;
    esac
    return 1
}

# The 32 GB SanDisk profile uses different boot parameters for the header,
# fill, and daily root stages. Keep each assembled bundle as a pair so a
# resumed install boots the right one after a restart.
nand_prepare_32g_bundles() {
    local stage dst
    [ -s "$ROOT/build/linux/arch/arm/boot/zImage" ] || fail "32 GB NAND install needs a locally built kernel"
    for stage in header fill daily; do
        in_docker "bash scripts/nand-dtb-32g-$stage.sh" \
            || fail "could not assemble the 32 GB $stage boot image"
        dst="$NVS/boot/$stage"
        mkdir -p "$dst"
        cp "$ROOT/output/staging-loader.bin" "$ROOT/output/staging-bundle.bin" "$dst/"
        echo p105 > "$dst/board"
    done
    note "prepared 32 GB header, fill and daily boot images from this kernel"
}

nand_verify_ios9_deck() {   # refuse the unmodified 12H321 release package
    local tmp
    mkdir -p "$ROOT/build/app"
    tmp=$(mktemp -d "$ROOT/build/app/verify.XXXXXX") || fail "package check workdir"
    dpkg-deb -x "$1" "$tmp" || fail "could not unpack the iOS 9 app package"
    [ -s "$tmp/usr/libexec/cascadia-helper" ] &&
        LC_ALL=C grep -aqF '13G36' "$tmp/usr/libexec/cascadia-helper" &&
        LC_ALL=C grep -aqF "TARGET_BUILD = '13G36'" "$tmp/Applications/Cascadia.app/www/index.html" \
        || fail "the app package is not the iPad2,5 13G36 port"
    rm -rf "$tmp"
}

# On Linux the release app is rebuilt for 13G36 using its exact pinned bytes;
# the installed iPad's ldid signs both patched executables in /tmp. A Mac may
# instead pass a source-built DECK. This happens before Data is resized.
nand_prepare_ios9_deck() {
    local source work out signed_helper signed_app
    mkdir -p "$ROOT/build/app"
    if [ -n "${DECK:-}" ]; then
        [ -s "$DECK" ] || fail "DECK=$DECK is missing"
        nand_verify_ios9_deck "$DECK"
        return
    fi
    out="$ROOT/build/app/cascadia-ios9.deb"
    if [ -s "$out" ]; then
        nand_verify_ios9_deck "$out"
        DECK="$out"; export DECK
        return
    fi
    if NV ios-buildable; then
        IOS_BUILD=13G36 sh "$ROOT/app/build.sh" || fail "building the iOS 9 app from source"
        out="$ROOT/build/app/cascadia.deb"
        nand_verify_ios9_deck "$out"
        DECK="$out"; export DECK
        return
    fi
    source="$ROOT/build/app/cascadia-12H321.deb"
    NV release-file cascadia.deb "$source" || fail "the pinned source app is unavailable"
    work="$ROOT/build/app/ios9-port-$(date +%s)"
    python3 "$ROOT/tools/port-ios9-app.py" prepare "$source" "$work" || fail "preparing the iOS 9 app"
    . "$ROOT/tools/ios-ssh.sh"
    ios_setup ios9sign
    ios_check_model
    [ "$(ios 'sysctl -n kern.osversion' </dev/null)" = 13G36 ] || fail "the iPad is not running iOS build 13G36"
    ios 'command -v ldid >/dev/null' </dev/null || fail "ldid is needed on the jailbroken iPad to sign the iOS 9 app"
    ios 'cat > /tmp/cascadia-port-helper && ldid -S /tmp/cascadia-port-helper' \
        < "$work/pkg/usr/libexec/cascadia-helper" || fail "signing the iOS 9 helper"
    ios 'cat > /tmp/cascadia-port-app && ldid -S /tmp/cascadia-port-app' \
        < "$work/pkg/Applications/Cascadia.app/Cascadia" || fail "signing the iOS 9 app"
    signed_helper="$work/helper.signed"; signed_app="$work/app.signed"
    ios 'cat /tmp/cascadia-port-helper' </dev/null > "$signed_helper" || fail "reading the signed helper"
    ios 'cat /tmp/cascadia-port-app' </dev/null > "$signed_app" || fail "reading the signed app"
    ios 'rm -f /tmp/cascadia-port-helper /tmp/cascadia-port-app' </dev/null || fail "cleaning iOS signing files"
    python3 "$ROOT/tools/port-ios9-app.py" package "$work" "$signed_helper" "$signed_app" "$out" \
        || fail "packaging the iOS 9 app"
    nand_verify_ios9_deck "$out"
    DECK="$out"; export DECK
}

nand_ram_image() {
    if [ "${NAND_PROFILE:-}" = 32g ]; then
        if [ "$(nv_st flow)" = done-create ]; then
            echo "$NVS/boot/fill"
        else
            echo "$NVS/boot/header"
        fi
    else
        NV ram-image
    fi
}

# NAND or NFS, asked once.  Only "NAND1" / "NFS1" are taken: the 1 says the
# warning was read.
install_ask_disk() {
    local v
    v=$(sed -n 's/^disk=//p' "$INSTALL_CONF" 2>/dev/null | tail -1)
    if [ -z "$v" ] && [ -n "${DISK:-}" ]; then
        v=$DISK
        case "$v" in nand|nfs) mkdir -p "$ROOT/build"; echo "disk=$v" >> "$INSTALL_CONF" ;; esac
    fi
    case "$v" in nand|nfs) echo "$v"; return 0 ;; esac
    [ -t 0 ] || fail "where Linux lives is asked once, at a terminal: run ./cascadia a5 install in one"
    cat >&2 <<'EOF'

    Where should Linux live?

      NAND  On the iPad itself, next to iOS.  The installer shrinks iOS's Data
            partition (by 8 GiB unless you choose otherwise), makes a Linux
            volume in that space and puts the system on it.  Afterwards the
            iPad starts Linux with one tap in the Cascadia app: no computer.
            iOS and everything in it stay, but this rewrites the iPad's
            partition table and its flash translation layer.  Back the iPad
            up first (Finder / iTunes), and keep it charged and plugged in.
      NFS   On this computer, over the cable.  Nothing on the iPad changes;
            Linux runs only while the iPad is plugged in here.

    Recommended: NAND.
    If you really read the warning and the recommendation above, add the
    digit 1 right after your answer.

EOF
    while :; do
        read -r -p "    NAND or NFS: " v || fail "no answer"
        case "$v" in
            NAND1) v=nand; break ;;
            NFS1)  v=nfs; break ;;
            *) echo "    not accepted: read the text above again" >&2 ;;
        esac
    done
    mkdir -p "$ROOT/build"; echo "disk=$v" >> "$INSTALL_CONF"
    echo "$v"
}

# The volume's size in GiB, with iOS up: 8 suggested, 4 at least. Data keeps
# at least 2 GiB, including 1 GiB free. Asked on every run until the volume's
# making has begun (the answer before is the default then); from then on it
# is that one's.  NAND_SIZE=5 answers without asking.
nand_size_keep() {
    mkdir -p "$ROOT/build"
    grep -v '^nand_size=' "$INSTALL_CONF" > "$INSTALL_CONF.new" 2>/dev/null
    echo "nand_size=$1" >> "$INSTALL_CONF.new"; mv "$INSTALL_CONF.new" "$INSTALL_CONF"
}
install_nand_size() {
    local v max out had
    had=$(sed -n 's/^nand_size=//p' "$INSTALL_CONF" 2>/dev/null | tail -1)
    case "$(nv_st flow)" in
        create|done-create)
            if [ -n "$had" ]; then
                [ -z "${NAND_SIZE:-}" ] || [ "$NAND_SIZE" = "$had" ] ||
                    note "NAND_SIZE=$NAND_SIZE: the volume's making has begun at $had GiB, which it keeps" >&2
                echo "$had"; return 0
            fi ;;
    esac
    out=$(NV space) || { printf '%s\n' "$out" >&2; fail "could not read iOS's free space (above)"; }
    max=$(printf '%s\n' "$out" | sed -n 's/^max_gib=//p' | tail -1)
    [ -n "$max" ] || fail "could not read iOS's free space: $out"
    [ "$max" -ge 4 ] || fail "iOS's Data has room for ${max} GiB; Linux needs 4 at least.  Free space in iOS (Settings > General > Usage) and run this again"
    if [ -n "${NAND_SIZE:-}" ]; then
        case "$NAND_SIZE" in *[!0-9]*|'') fail "NAND_SIZE=$NAND_SIZE: a whole number of GiB, 4 to $max" ;; esac
        [ "$NAND_SIZE" -ge 4 ] && [ "$NAND_SIZE" -le "$max" ] || fail "NAND_SIZE=$NAND_SIZE: 4 to $max GiB here"
        nand_size_keep "$NAND_SIZE"; echo "$NAND_SIZE"; return 0
    fi
    local def=8; [ "$max" -lt 8 ] && def=$max
    [ -n "$had" ] && [ "$had" -ge 4 ] 2>/dev/null && [ "$had" -le "$max" ] && def=$had
    [ -t 0 ] || { nand_size_keep "$def"; echo "$def"; return 0; }
    echo "    The Linux volume: 4 to $max GiB (iOS Data keeps at least 2 GiB, including 1 GiB free)." >&2
    while :; do
        read -r -p "    size in GiB [$def]: " v || fail "no answer"
        v=${v:-$def}
        case "$v" in *[!0-9]*|'') ;; *) [ "$v" -ge 4 ] && [ "$v" -le "$max" ] && break ;; esac
        echo "    a whole number from 4 to $max" >&2
    done
    nand_size_keep "$v"
    echo "$v"
}

# Linux up over the cable, from iOS: FLASH_OUT=dir boots another bundle (the RAM
# root one, nand-volume ram-image).
nand_boot_linux() {   # [BUNDLE_DIR]
    note "booting Linux over the cable (about a minute)"
    FLASH_OUT="${1:-}" isub flash --kdfu
    nand_wait_ssh
}

nand_wait_ssh() {
    local i
    for i in $(seq 1 40); do lx_up && return 0; sleep 3; done
    note "no ssh to 10.55.0.2 yet: setting up this computer's side of the cable link"
    isub link
    for i in $(seq 1 19); do lx_up && return 0; sleep 3; done
    lx_up explain && return 0
    fail "SSH to 10.55.0.2 is not ready.  Leave the iPad in Linux and rerun the same command after checking the message above."
}

# Linux -> iOS: with the cable in, a reboot comes back in iOS.
nand_back_to_ios() {
    note "restarting the iPad into iOS"
    ssh -o ConnectTimeout=5 -o BatchMode=yes root@10.55.0.2 'sync; reboot' </dev/null >/dev/null 2>&1 || true
    echo "    Wait for iOS, unlock it (keep the cable in)."
    ask "iOS is up and unlocked?" || fail "run ./cascadia a5 install again when it is"
}

ios_restart_cleanly() {
    echo "    Restart iOS cleanly now: hold Power, slide to power off, then turn it"
    echo "    on again.  Unlock it once it is up; keep the cable in."
    ask "iOS is up again and unlocked?" || fail "run ./cascadia a5 install again when it is"
}

# The Linux volume, made and filled with ROOT_TAR.  Re-entrant: each pass looks at
# the iPad and the state and does one step.
nand_install_volume() {   # SIZE_GIB ROOT_TAR
    local size="$1" tar="$2" n
    if [ "${NAND_PROFILE:-}" = 32g ] && [ "$(nv_st flow)" != create ] &&
       [ "$(nv_st flow)" != done-create ]; then
        if ! lx_up; then
            nand_boot_linux "$NVS/boot/header"
        fi
        NV preflight32 || fail "the exact 32 GB NAND profile did not pass its read-only preflight"
        nand_back_to_ios
    fi
    for n in $(seq 1 16); do
        nv_filled && return 0
        if lx_up; then
            if [ "$(nv_st flow)" = create ] && [ "$(nv_st shrunk_restarted)" = 1 ] && ! nv_header_done; then
                NV create "${size}G" || fail "the header write stopped (above).  Do not boot iOS; run ./cascadia a5 install again"
                nand_back_to_ios
            elif [ "$(nv_st flow)" = done-create ]; then
                NV fill "$tar" || fail "the fill stopped (above); run ./cascadia a5 install again to redo it"
            else
                nand_back_to_ios
            fi
            continue
        fi
        if [ "$(nv_st flow)" = done-create ]; then
            nand_boot_linux "$(nand_ram_image)"; continue
        fi
        NV create "${size}G" || fail "stopped (above); run ./cascadia a5 install again to carry on"
        if [ "$(nv_st flow)" = done-create ] ||
           { [ "$(nv_st shrunk_restarted)" = 1 ] && ! nv_header_done; }; then
            nand_boot_linux "$(nand_ram_image)"
        else
            ios_restart_cleanly
        fi
    done
    fail "the volume steps did not finish; ./cascadia a5 nand-volume status shows where the iPad is"
}

# iOS: the app, kloader, the PC-less iBEC and the boot files at System's root.
nand_install_ios() {
    local ipsw out="$ROOT/build/pcless/out"
    ipsw=$(find_ipsw) || fail "no IPSW (step 4)"
    python3 "$ROOT/scripts/make-pcless.py" --ipsw "$ipsw" --bundle "$ROOT/output/staging-bundle.bin" \
        --devicetree "$ROOT/build/firmware/DeviceTree.dec" --out "$out" | sed 's/^/    /' \
        || fail "the boot files did not build (above)"
    # the app: given (DECK=, a release's), built here (a Mac with Xcode, ldid
    # and dpkg), or the release's (Linux, or a Mac without them)
    local deck="${DECK:-$ROOT/build/app/cascadia.deb}"
    if [ ! -s "$deck" ]; then
        if NV ios-buildable; then
            sh "$ROOT/app/build.sh" || fail "the app did not build (above)"
        else
            note "the Cascadia app from the release (building it needs a Mac with Xcode, ldid and dpkg)"
            deck="$ROOT/build/nand-volume/cascadia.deb"
            NV release-file cascadia.deb "$deck" || fail "no app (above)"
        fi
    fi
    OUT="$out" DECK="$deck" RELEASE="${RELEASE:-}" CHANNEL="${CHANNEL:-stable}" bash "$ROOT/app/install-dev.sh" || fail "installing on iOS stopped (above)"
}

# ---------------------------------------------------------------- uninstall --
# The Linux volume's space back to iOS's Data; the app and the boot files off.
nand_uninstall() {
    local n
    for n in $(seq 1 16); do
        if lx_up; then
            if [ "$(nv_st flow)" = remove ] && ! nv_header_done; then
                NV remove || fail "the header write stopped (above).  Do not boot iOS; run ./cascadia a5 uninstall again"
            fi
            nand_back_to_ios
            continue
        fi
        case "$(nv_st flow)" in
            done-remove) break ;;
            remove)
                if nv_header_done; then
                    NV remove || fail "stopped (above); run ./cascadia a5 uninstall again"
                    [ "$(nv_st flow)" = done-remove ] && break
                    ios_restart_cleanly
                else
                    nand_boot_linux "$(NV ram-image)"
                fi ;;
            *)
                NV remove || fail "stopped (above): nothing changed"
                [ "$(nv_st flow)" = remove ] && nand_boot_linux "$(NV ram-image)" ;;
        esac
    done
    [ "$(nv_st flow)" = done-remove ] || fail "the removal did not finish; ./cascadia a5 nand-volume status shows where the iPad is"
    . "$ROOT/tools/ios-ssh.sh"
    ios_setup uninstall
    ios_check_model
    say "the app and the boot files"
    ios "dpkg -r org.cascadia.boot 2>&1 | tail -2; rm -f /kernelcache /ramdisk /devicetree /var/root/go; rm -rf /var/root/cascadia; su mobile -c uicache; sync; sleep 20; sync" </dev/null \
        | sed 's/^/    /' || fail "removing the app stopped (above)"
    grep -v -e '^disk=' -e '^nand_size=' -e '^nand_profile=' "$INSTALL_CONF" > "$INSTALL_CONF.new" 2>/dev/null; mv "$INSTALL_CONF.new" "$INSTALL_CONF"
    say "done: the iPad is back to iOS alone"
}
