#!/bin/bash
# build.sh -- builds mtlog for the iPad 4 (iOS 8.4.1, armv7) on a Linux host, with no Mac.
#
# The distro ld64.lld does not support armv7, so the object files are compiled here (clang,
# no SDK: inc/ has a minimal libc header) and linked ON THE IPAD with the odcctools ld
# (Cydia: odcctools 286-8 + uuid; ldid is already there; csu is not needed).  That ld is old,
# which shapes the build:
#   * it reads Mach-O dylibs, not .tbd, and iOS 8 has no dylib files: mkstubdylib.py makes stub
#     dylibs (install name + exported symbols) from ../stubs/*.tbd;
#   * -mno-movt -fno-pic -mdynamic-no-pic: it does not know movw/movt or PIC relocations;
#   * lazy binding does not work (its stubs and crt1 are from 2008), so every external is called
#     through a data word dyld binds at load (ptrs.s, macros injected below) and the one libgcc
#     helper needed (__udivsi3) is in div.c;
#   * entry is our own _start (start.s): at entry sp points at argc, no mach_header word.
# The service name is AppleMultitouchZ2SPI (iPad 4) instead of the mini's AppleMultitouchN1SPI.
#
#   needs: iproxy 2222 22 running, ./ios.sh (ssh to the iPad, password alpine) -- see ../ssh_config.
#   usage: IOS=/path/to/ios.sh ./build.sh      then on the iPad: /tmp/lk/mtlog SECONDS
set -e
cd "$(dirname "$0")"
IOS=${IOS:-/tmp/ios.sh}
W=${W:-/tmp/mtlog-build}
mkdir -p "$W/stubs"
FUNCS="IOConnectCallScalarMethod IOConnectMapMemory64 IODataQueueDataAvailable IODataQueueDequeue IOObjectRelease IOServiceClose IOServiceGetMatchingService IOServiceMatching IOServiceOpen mach_absolute_time printf putchar puts setvbuf usleep atoi"
python3 - "$FUNCS" "$W" <<'PY'
import sys, re
funcs, w = sys.argv[1].split(), sys.argv[2]
s = open('../mtlog.c').read()
s = s.replace('AppleMultitouchN1SPI', 'AppleMultitouchZ2SPI')
s = s.replace('end = mach_absolute_time() + (uint64_t)secs * 1000000000ULL * tb.denom / tb.numer;',
              'end = mach_absolute_time() + (uint64_t)secs * ((1000000000u / tb.numer) * tb.denom);')
s = s.replace('printf("%9.3f ", (double)(t - t0) / 1000);',
              '{ uint32_t us = (uint32_t)(t - t0); printf("%4u.%06u ", us / 1000000, us % 1000000); }')
blk = "\n/* no lazy stubs: call through data words dyld binds at load (ptrs.s) */\n"
blk += "".join(f"extern __typeof__(&{f}) p_{f};\n#define {f} (*p_{f})\n" for f in funcs)
blk += "extern __typeof__(&mach_timebase_info) p_mach_timebase_info;\n"
s = s.replace("static void hexline", blk + "\nstatic void hexline", 1)
s = s.replace("kern_return_t mach_timebase_info(struct mach_timebase_info *);",
              "kern_return_t mach_timebase_info(struct mach_timebase_info *);", 1)
s = re.sub(r'(?<!struct )mach_timebase_info\(&tb\)', '(*p_mach_timebase_info)(&tb)', s)
open(w + '/mtlog.c', 'w').write(s)
open(w + '/ptrs.s', 'w').write('\t.data\n\t.align 2\n' + "".join(
    f"\t.globl _p_{f}\n_p_{f}:\t.long\t_{f}\n" for f in funcs + ['mach_timebase_info', 'exit']))
PY
# the extern for p_mach_timebase_info must follow the struct declaration: move it after the prototype
python3 - "$W" <<'PY'
import sys
p = sys.argv[1] + '/mtlog.c'
s = open(p).read()
s = s.replace("extern __typeof__(&mach_timebase_info) p_mach_timebase_info;\n", "", 1)
s = s.replace("uint64_t mach_absolute_time(void);", "uint64_t mach_absolute_time(void);\nextern __typeof__(&mach_timebase_info) p_mach_timebase_info;", 1)
open(p, 'w').write(s)
PY
CC="clang --target=armv7-apple-ios8.0 -marm -mno-movt -fno-pic -mdynamic-no-pic -Os -nostdinc -I$PWD/inc -I$PWD"
$CC -c "$W/mtlog.c" -o "$W/mtlog.o"
$CC -c div.c -o "$W/div.o"
clang --target=armv7-apple-ios8.0 -marm -c "$W/ptrs.s" -o "$W/ptrs.o"
clang --target=armv7-apple-ios8.0 -marm -c start.s -o "$W/start.o"
# the only link-time dependency set; _exit is not in the stock libSystem stub list
sed 's/symbols:         \[/symbols:         [ _exit, /' ../stubs/libSystem.tbd > "$W/stubs/libSystem.tbd"
python3 ../mkstubdylib.py "$W/stubs/libSystem.tbd" "$W/libSystem.B.dylib"
python3 ../mkstubdylib.py ../stubs/IOKit.tbd "$W/IOKit"
python3 ../mkstubdylib.py ../stubs/CoreFoundation.tbd "$W/CoreFoundation"
$IOS 'mkdir -p /tmp/lk'
for f in mtlog.o div.o ptrs.o start.o libSystem.B.dylib IOKit CoreFoundation; do cat "$W/$f" | $IOS "cat > /tmp/lk/$f"; done
$IOS 'cd /tmp/lk && /usr/bin/ld -arch armv7 -e _start -o mtlog start.o mtlog.o div.o ptrs.o libSystem.B.dylib IOKit CoreFoundation && /usr/bin/ldid -S mtlog && ls -l mtlog'
