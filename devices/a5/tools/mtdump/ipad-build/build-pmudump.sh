#!/bin/bash
# build-pmudump.sh -- like build.sh, for pmudump.c (see there for why every step is the way it is).
set -e
cd "$(dirname "$0")"
IOS=${IOS:-/tmp/ios.sh}
W=${W:-/tmp/pmudump-build}
mkdir -p "$W/stubs"
FUNCS="IOServiceMatching IOServiceGetMatchingService IORegistryEntryCreateCFProperty CFStringCreateWithCString CFDataGetBytePtr CFDataGetLength CFGetTypeID CFDataGetTypeID printf exit"
python3 - "$FUNCS" "$W" <<'PY'
import sys
funcs, w = sys.argv[1].split(), sys.argv[2]
open(w + '/ptrs.s', 'w').write('\t.data\n\t.align 2\n' + "".join(f"\t.globl _p_{f}\n_p_{f}:\t.long\t_{f}\n" for f in funcs))
PY
CC="clang --target=armv7-apple-ios8.0 -marm -mno-movt -fno-pic -mdynamic-no-pic -Os -nostdinc -I$PWD/inc -I$PWD"
$CC -c pmudump.c -o "$W/pmudump.o"
clang --target=armv7-apple-ios8.0 -marm -c "$W/ptrs.s" -o "$W/ptrs.o"
clang --target=armv7-apple-ios8.0 -marm -c start.s -o "$W/start.o"
sed 's/symbols:         \[/symbols:         [ _exit, /' ../stubs/libSystem.tbd > "$W/stubs/libSystem.tbd"
python3 ../mkstubdylib.py "$W/stubs/libSystem.tbd" "$W/libSystem.B.dylib"
python3 ../mkstubdylib.py ../stubs/IOKit.tbd "$W/IOKit"
python3 ../mkstubdylib.py ../stubs/CoreFoundation.tbd "$W/CoreFoundation"
$IOS 'mkdir -p /tmp/lk'
for f in pmudump.o ptrs.o start.o libSystem.B.dylib IOKit CoreFoundation; do cat "$W/$f" | $IOS "cat > /tmp/lk/$f"; done
$IOS 'cd /tmp/lk && /usr/bin/ld -arch armv7 -e _start -o pmudump start.o pmudump.o ptrs.o libSystem.B.dylib IOKit CoreFoundation && /usr/bin/ldid -S pmudump && ls -l pmudump'
