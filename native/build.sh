#!/bin/sh
# Android's side: libscreen (screen, touch, sound, video), libcam (cameras), libpty (terminal), libimage (firmware images), libgpu (what Android's GPU driver sets). Output build/lib. Needs the NDK
set -e; cd "$(dirname "$0")/.."; . tools/env.sh; need "the Android NDK" "$NDKBIN"; T=build/o/native; O=build/lib; mkdir -p $T $O
# libscreen uses more of Android than the NDK's headers of API 31 name, and looks it up itself: empty libraries with the right names are enough for the linker
printf '.text\n' > $T/e.s; clang -target aarch64-linux-android31 -c $T/e.s -o $T/e.o; for l in c dl android log nativewindow aaudio mediandk; do $LINK -shared -soname lib$l.so $T/e.o -o $T/stub_$l.so; done
clang++ -target aarch64-linux-android31 -Iprotocol -mno-outline-atomics -ffreestanding -nostdinc -nostdinc++ -O2 -fPIC -fno-exceptions -fno-rtti -fno-stack-protector -fno-threadsafe-statics -fvisibility=hidden -std=c++20 -Wall -Wno-return-type-c-linkage -Wno-unused -c native/screen.cc -o $T/screen.o
$LINK -shared -soname libscreen.so -Bsymbolic --hash-style=gnu -z max-page-size=16384 --unresolved-symbols=ignore-all --no-as-needed $T/screen.o $T/stub_android.so $T/stub_nativewindow.so $T/stub_log.so $T/stub_aaudio.so $T/stub_mediandk.so $T/stub_c.so $T/stub_dl.so -o $O/libscreen.so
N="$NDKBIN/aarch64-linux-android31-clang++ -Iprotocol -std=c++20 -O2 -fPIC -shared -s -fno-exceptions -fno-rtti -fno-threadsafe-statics -fvisibility=hidden -nostdlib++ -Wall -Wno-unused -Wno-parentheses -Wl,-z,max-page-size=16384 -Wl,--no-undefined"
$N native/camera.cc -o $O/libcam.so -lcamera2ndk -lmediandk -ljnigraphics -lnativewindow -landroid -llog; $N native/pty.cc -o $O/libpty.so; $N native/image.cc -o $O/libimage.so; $N native/gpu.cc -o $O/libgpu.so -lEGL -lGLESv2
$NDKBIN/aarch64-linux-android31-clang++ -std=c++20 -O2 -fPIE -pie -s -fno-exceptions -fno-rtti -fno-threadsafe-statics -nostdlib++ -Wall -Wextra -Werror -Wno-unused-parameter -Wl,-z,max-page-size=16384 native/boost.cc -o $O/libboost.so
ls -la $O
