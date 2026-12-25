#!/usr/bin/env bash
# No device, network, keys or real sleeps. Exercise the installer's SSH wait.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/nand-volume/install-steps.sh"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT

note() { printf '%s\n' "$*"; }
fail() { printf 'error: %s\n' "$*"; exit 1; }
isub() {
    [ "$*" = link ] || exit 99
    echo link >> "$t/events"
}
sleep() { [ "$*" = 3 ] || exit 98; }
ssh() {
    # Fail closed if host, options, or remote command change.
    if [ "$#" != 6 ] || [ "$*" != '-o ConnectTimeout=4 -o BatchMode=yes root@10.55.0.2 true' ]; then
        echo unexpected >> "$t/events"
        return 1
    fi
    echo probe >> "$t/events"
    echo private-stdout
    echo "private-stderr $message" >&2
    [ "$(grep -c '^probe$' "$t/events")" = "$success_at" ]
}
run_case() {
    local message=$1 success_at=$2 expected=$3 status=0
    : > "$t/events"
    (nand_wait_ssh) > "$t/output" 2>&1 || status=$?
    if [ "$success_at" = never ]; then
        [ "$status" = 1 ]
        grep -q '^error: SSH to 10.55.0.2' "$t/output"
        grep -Fq "$expected" "$t/output"
        success_at=60
    else
        [ "$status" = 0 ]
        if grep -Eq '^error:|login failed' "$t/output"; then exit 1; fi
    fi
    [ "$(grep -c '^probe$' "$t/events")" = "$success_at" ]
    [ "$(grep -c '^link$' "$t/events")" = "$((success_at > 40))" ]
    if grep -Eq 'private-|unexpected' "$t/events" "$t/output"; then exit 1; fi
}
run_case 'Host key verification failed.' never 'verify the host key'
run_case 'REMOTE HOST IDENTIFICATION HAS CHANGED! Host key verification failed' never 'changed host key'
run_case 'UNPROTECTED PRIVATE KEY FILE! Permission denied (publickey).' never 'local key'
run_case 'signing failed' never 'SSH agent'
run_case 'root@10.55.0.2: Permission denied (publickey).' never 'login failed'
run_case 'Too many authentication failures' never 'login failed'
run_case 'Connection refused' never 'refused SSH'
run_case 'No route to host' never 'USB network link'
run_case 'Operation timed out' never 'USB network link'
run_case 'Connection timed out' never 'USB network link'
run_case 'no diagnostic matches' never 'session failed'
run_case 'Permission denied (publickey).' 1 ''
run_case 'Permission denied (publickey).' 40 ''
run_case 'Permission denied (publickey).' 41 ''
run_case 'Permission denied (publickey).' 60 ''
echo '15 USB SSH diagnostic checks passed'
