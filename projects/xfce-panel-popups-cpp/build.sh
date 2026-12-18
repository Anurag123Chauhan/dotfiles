#!/bin/bash
set -e
cd "$(dirname "$0")"
SDK=$PWD/sdk/usr
LIBDIR=$SDK/lib/x86_64-linux-gnu
mkdir -p "$LIBDIR" bin
# dev packages only ship .so symlinks in the SDK; point them at system runtimes
for spec in "wnck-3.0:libwnck-3.so.*" "xfconf-0:libxfconf-0.so.*" "nm:libnm.so.*" "xapp:libxapp.so.*" "json-glib-1.0:libjson-glib-1.0.so.*"; do
  name=${spec%%:*}; pat=${spec##*:}
  if [ ! -e "$LIBDIR/lib$name.so" ]; then
    src=$(ls /usr/lib/x86_64-linux-gnu/$pat 2>/dev/null | sort -V | tail -1)
    [ -n "$src" ] && ln -sf "$src" "$LIBDIR/lib$name.so"
  fi
done
SYS_CFLAGS=$(pkg-config --cflags gtk+-3.0 gio-unix-2.0 dbus-1)
SYS_LIBS=$(pkg-config --libs gtk+-3.0 gio-unix-2.0 dbus-1)
SDK_CFLAGS="-I$SDK/include/libwnck-3.0 -I$SDK/include/xfce4/xfconf-0 -I$SDK/include/libnm -I$SDK/include/xapp -I$SDK/include/json-glib-1.0"
SDK_LIBS="-L$LIBDIR -lwnck-3.0 -lxfconf-0 -lnm -lxapp -ljson-glib-1.0"
CXXFLAGS="-std=c++17 -O2 -Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-parameter -DWNCK_I_KNOW_THIS_IS_UNSTABLE"
echo "== islands =="
g++ $CXXFLAGS src/islands.cpp -o bin/xfce-panel-islands \
  $SYS_CFLAGS $SDK_CFLAGS $SYS_LIBS $SDK_LIBS -lm
echo "== popups =="
g++ $CXXFLAGS src/main.cpp src/popup_base.cpp src/popups_simple.cpp src/connectivity.cpp src/media.cpp src/apps.cpp \
  -o bin/xfce-panel-popups \
  $SYS_CFLAGS $SDK_CFLAGS $SYS_LIBS $SDK_LIBS -lm
cp -n ~/.local/share/xfce-panel-popups/popups.css . 2>/dev/null || true
echo "built: bin/xfce-panel-islands bin/xfce-panel-popups"
