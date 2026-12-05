#!/bin/sh
set -e
ROOT=$(cd "$(dirname "$0")" && pwd)
B=/home/flux/ndk/android-ndk-r28c/toolchains/llvm/prebuilt/linux-x86_64/bin
INC=/tmp/opencode/LeviLauncher-Android/app/src/main/cpp/preloader/include
SYS=/home/flux/ndk/android-ndk-r28c/toolchains/llvm/prebuilt/linux-x86_64/sysroot
CLIB=$SYS/usr/lib/aarch64-linux-android
QJ=$ROOT/quickjs
for q in quickjs.c dtoa.c libregexp.c libunicode.c; do
  qemu-x86_64 $B/clang --target=aarch64-linux-android34 -O2 -fPIC -mno-outline-atomics \
    -DCONFIG_VERSION='"leviforge"' -I$QJ -c $QJ/$q -o $ROOT/$q.o
done
aarch64-linux-gnu-as -march=armv8-a -o $ROOT/cap.o $ROOT/cap.S
qemu-x86_64 $B/clang++ --target=aarch64-linux-android34 -std=c++20 -O0 \
  -fPIC -mno-outline-atomics -I$INC -I/home/flux/fmt/include -I. -DFMT_HEADER_ONLY -c ForgeHost.cpp -o ForgeHost.o
$B/ld.lld -shared -o liblevicontrol.so.tmp ForgeHost.o $ROOT/cap.o \
  $ROOT/quickjs.c.o $ROOT/dtoa.c.o $ROOT/libregexp.c.o $ROOT/libunicode.c.o \
  $CLIB/libc++_shared.so $SYS/usr/lib/aarch64-linux-android/34/libc.so \
  $SYS/usr/lib/aarch64-linux-android/34/libdl.so \
  $SYS/usr/lib/aarch64-linux-android/34/libm.so
mv liblevicontrol.so.tmp libforge_host.so
readelf -d libforge_host.so | grep NEEDED
