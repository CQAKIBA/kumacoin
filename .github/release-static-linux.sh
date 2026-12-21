#!/usr/bin/env bash
set -euo pipefail
variant=$1
source_dir=$2
arch=$(uname -m)
case "$arch" in x86_64|aarch64) ;; *) exit 1 ;; esac
sudo apt-get update
sudo apt-get install -y --no-install-recommends \
    build-essential pkg-config libboost-system-dev libboost-filesystem-dev \
    libboost-program-options-dev libboost-thread-dev libssl-dev libdb5.3++-dev
case "$variant" in
cui)
    mkdir -p "$source_dir/src/obj"
    make -C "$source_dir/src" -f makefile.unix -j4 USE_UPNP=- STATIC=all LDFLAGS=-static CXXFLAGS="-std=c++17 -g0"
    binary="$source_dir/src/kumacoind"
    name=kumacoind
    ;;
gui)
    sudo apt-get install -y --no-install-recommends \
        qttools5-dev-tools flex bison meson ninja-build xkb-data xvfb xauth fonts-dejavu-core \
        libxcb1-dev libxcb-render0-dev libxcb-shape0-dev libxcb-randr0-dev libxcb-xfixes0-dev \
        libxcb-xkb-dev libxcb-sync-dev libxcb-shm0-dev libxcb-xinerama0-dev libxcb-xinput-dev \
        libxcb-icccm4-dev libxcb-image0-dev libxcb-keysyms1-dev libxcb-render-util0-dev libxcb-util-dev \
        libx11-dev libx11-xcb-dev libxrender-dev libxext-dev libxau-dev libxdmcp-dev \
        libfontconfig-dev libfreetype-dev libexpat1-dev libbrotli-dev libpng-dev libbz2-dev uuid-dev zlib1g-dev
    build_root=$(mktemp -d)
    git clone --depth 1 --branch xkbcommon-1.6.0 https://github.com/xkbcommon/libxkbcommon.git "$build_root/xkbcommon"
    meson setup "$build_root/xkb-build" "$build_root/xkbcommon" --prefix "$build_root/deps" --libdir lib \
        -Ddefault_library=static -Denable-wayland=false -Denable-docs=false -Denable-tools=false
    meson compile -C "$build_root/xkb-build" -j4
    meson install -C "$build_root/xkb-build"
    export PKG_CONFIG_PATH="$build_root/deps/lib/pkgconfig"
    cd "$build_root"
    qt_archive=qtbase-everywhere-opensource-src-5.15.19.tar.xz
    curl --fail --location --retry 3 "https://download.qt.io/archive/qt/5.15/5.15.19/submodules/$qt_archive" -o "$qt_archive"
    printf '%s  %s\n' 51e91c73abacab81e64efd01bf95794e79c0e605ad80947a024769f0dd620a32 "$qt_archive" | sha256sum -c -
    mkdir qt-src qt-build app-build
    tar -xf "$qt_archive" -C qt-src --strip-components=1
    cd qt-build
    ../qt-src/configure -prefix "$build_root/qt" -opensource -confirm-license -release -static \
        -nomake examples -nomake tests -no-opengl -no-feature-vulkan -no-dbus -no-glib -no-icu -no-openssl \
        -qt-zlib -qt-libpng -qt-libjpeg -qt-pcre -system-freetype -qt-harfbuzz -xcb -fontconfig \
        -no-eglfs -no-kms -no-gbm -no-linuxfb -no-cups -no-libproxy -no-sql-sqlite -no-feature-gtk3 \
        -I "$build_root/deps/include" -L "$build_root/deps/lib"
    make -j4
    make install
    cd "$build_root/app-build"
    arch_flags=()
    if [ "$arch" = aarch64 ]; then arch_flags=(-after QMAKE_CXXFLAGS-=-msse2 QMAKE_CFLAGS-=-msse2); fi
    "$build_root/qt/bin/qmake" "$source_dir/kumacoin-qt.pro" USE_UPNP=- CONFIG+=release CONFIG+=c++17 \
        QMAKE_LRELEASE=/usr/lib/qt5/bin/lrelease QMAKE_LFLAGS+=-static \
        "QMAKE_LIBDIR+=$build_root/deps/lib" "QTPLUGIN+=qxcb qoffscreen" \
        'QMAKE_LIBS+=-lexpat -luuid -lpng16 -lbrotlidec -lbrotlicommon -lbz2 -lz -lxcb-util -lXau -lXdmcp' "${arch_flags[@]}"
    make -j4
    binary="$build_root/app-build/kumacoin-qt"
    name=kumacoin-qt
    ;;
*) exit 1 ;;
esac
file "$binary"
if readelf -d "$binary" | grep '(NEEDED)'; then
    echo "Unexpected shared-library dependency" >&2
    exit 1
fi
if readelf -l "$binary" | grep 'Requesting program interpreter'; then
    echo "Unexpected dynamic loader" >&2
    exit 1
fi
case "$arch" in
x86_64) readelf -h "$binary" | grep 'Advanced Micro Devices X86-64' ;;
aarch64) readelf -h "$binary" | grep 'AArch64' ;;
esac
pkg=$(mktemp -d)
install -m 755 "$binary" "$pkg/$name"
strip "$pkg/$name"
install -m 644 "$source_dir/COPYING" "$source_dir/unofficial_mod.md" "$source_dir/FAUCET.md" "$pkg/"
data=$(mktemp -d)
set +e
if [ "$variant" = gui ]; then
    timeout 25s xvfb-run -a "$pkg/$name" -datadir="$data" -testnet -listen=0 -dnsseed=0 -discover=0 -connect=127.0.0.1:1 -staking=0
else
    rpc_password=$(openssl rand -hex 24)
    timeout 25s "$pkg/$name" -datadir="$data" -testnet -rpcuser=static-smoke -rpcpassword="$rpc_password" -listen=0 -dnsseed=0 -discover=0 -connect=127.0.0.1:1 -staking=0 -printtoconsole > "$data/startup.txt"
fi
status=$?
set -e
test "$status" -eq 124
grep -rE 'mapWallet.size\(\)|Done loading|ThreadSocketHandler started' "$data" --include=debug.log --include=startup.txt
mkdir -p "$GITHUB_WORKSPACE/release-assets"
out="$GITHUB_WORKSPACE/release-assets/$name-linux-$arch.tar.gz"
tar -czf "$out" -C "$pkg" "$name" COPYING unofficial_mod.md FAUCET.md
tar -tzf "$out"
sha256sum "$out"
