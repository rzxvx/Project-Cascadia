#!/usr/bin/env bash
# Upload the current bundle (default output/staging-bundle.bin) and wait for ssh on Linux. exit 0 = up, 1 = not up.
cd "$(dirname "$0")/.." || exit 2
(SHOT=/tmp/run.jpg CAMERA_CMD=true SHOT_DELAY=2 NOWAIT=1 BUNDLE="${BUNDLE:-output/staging-bundle.bin}" timeout 290 ./tools/dbg-cycle.sh > /tmp/p102-run.log 2>&1)
for i in $(seq 1 25); do ping -c1 -W1 10.55.0.2 >/dev/null 2>&1 && break; sleep 3; done
sleep 12
[ -n "${KEEPWDT_BUILD:-1}" ] && ./tools/p102-wdt-disarm.sh >/dev/null 2>&1
ssh -o BatchMode=yes -o ConnectTimeout=8 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@10.55.0.2 'echo up $(uname -r) cpus=$(nproc)' </dev/null 2>/dev/null
