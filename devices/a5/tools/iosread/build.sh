T=$THEOS/toolchain/linux/iphone/bin; SDK=$THEOS/sdks/iPhoneOS9.3.sdk; export LD_LIBRARY_PATH=$THEOS/toolchain/linux/iphone/lib
set -e; cd /out
for t in "$@"; do
  $T/clang -target armv7-apple-ios8.0 -isysroot $SDK -marm -Os -c $t.c -o /tmp/$t.o
  $T/clang -target armv7-apple-ios8.0 -isysroot $SDK -marm -Os -fno-builtin -c libcx.c -o /tmp/libcx.o
  $T/clang -target armv7-apple-ios8.0 -isysroot $SDK -fuse-ld=$T/ld64 /tmp/$t.o /tmp/libcx.o -o $t -framework IOKit -framework CoreFoundation 2>&1 | grep -v warning || true
  $T/ldid -S/ent/tfp0.entitlements $t && echo "ok $t"
done
