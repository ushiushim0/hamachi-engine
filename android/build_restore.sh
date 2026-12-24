#!/bin/bash
# Builds the installer's libraries for Android arm64 into
# build/android/restore/libhengerestore.a, from the same vendored sources and
# in the same way as tools/build_ios_restore.sh does for iOS: libplist,
# libimobiledevice-glue, libusbmuxd, libimobiledevice, libtatsu, libirecovery,
# usbmuxd, idevicerestore, mbedtls (here also the TLS for the signing server),
# libzip (cmake), HengeVM's libusb stand-in and install driver, and
# android/host/curl_shim_android.c in place of the iOS curl stand-in.
#   NDK=/path/to/android-ndk CMAKE=/path/to/cmake android/build_restore.sh
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TP="$ROOT/third_party"
NDK="${NDK:-$ROOT/../toolchain/android-ndk-r28c}"
CMAKE="${CMAKE:-$ROOT/../toolchain/cmake/bin/cmake}"
API="${API:-31}"
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) HOST_TAG=windows-x86_64; EXE=.exe ;;
    Darwin) HOST_TAG=darwin-x86_64; EXE= ;;
    *) HOST_TAG=linux-x86_64; EXE= ;;
esac
LLVM="$NDK/toolchains/llvm/prebuilt/$HOST_TAG/bin"
CC=("$LLVM/clang$EXE" --target=aarch64-linux-android$API)
AR="$LLVM/llvm-ar$EXE"
SYSROOT="$NDK/toolchains/llvm/prebuilt/$HOST_TAG/sysroot"
# BUILD: where the libraries go (android/Makefile passes its $(B)); PIC=1 for the app's shared library.
BUILD="${BUILD:-$ROOT/build/android}"
OUT="$BUILD/restore"
DEPS="$BUILD/deps"
mkdir -p "$OUT"
PICFLAG=()
[ "${PIC:-0}" = 1 ] && PICFLAG=(-fPIC)
# assert() and the like name their file: from the source tree on, not with the folders of the PC it was built on
TREE="$(cygpath -m "$ROOT" 2>/dev/null || echo "$ROOT")"
COMMON=("${PICFLAG[@]}" "-ffile-prefix-map=$TREE/=" -O2 -g -w -D_GNU_SOURCE -DHAVE_CONFIG_H -I"$ROOT/android/restore_config" -I"$TP/restore_config" -I"$TP"
        -I"$TP/libusb-1.0" -I"$TP/curl_include"
        -I"$TP/libplist/include" -I"$TP/libimobiledevice-glue/include" -I"$TP/libusbmuxd/include"
        -I"$TP/libimobiledevice/include" -I"$TP/libimobiledevice" -I"$TP/libtatsu/include" -I"$TP/libirecovery/include"
        -I"$TP/libzip/lib" -I"$DEPS/libzip" -I"$TP/mbedtls/include")
OBJS=()
JOBS=()

compile() { # name extra-flags... -- files...
    local name=$1; shift
    local flags=()
    while [ "$1" != "--" ]; do flags+=("$1"); shift; done
    shift
    mkdir -p "$OUT/$name"
    for f in "$@"; do
        local o="$OUT/$name/$(basename "${f%.*}").o"
        if [ ! -f "$o" ] || [ "$f" -nt "$o" ]; then
            ( "${CC[@]}" "${COMMON[@]}" -I"$(dirname "$f")" "${flags[@]}" -c "$f" -o "$o" || { echo "FAILED: $f" >&2; exit 1; } ) &
            JOBS+=($!)
            if [ ${#JOBS[@]} -ge 8 ]; then wait "${JOBS[0]}" || FAILED=1; JOBS=("${JOBS[@]:1}"); fi
        fi
        OBJS+=("$o")
    done
}

# libzip: cmake makes its config headers and the library (zlib is the system's).
if [ ! -f "$DEPS/libzip/lib/libzip.a" ]; then
    "$CMAKE" -S "$TP/libzip" -B "$DEPS/libzip" -G Ninja -DCMAKE_MAKE_PROGRAM="$(dirname "$CMAKE")/ninja$EXE" \
        -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a \
        -DANDROID_PLATFORM=android-$API -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
        -DCMAKE_POSITION_INDEPENDENT_CODE=$([ "${PIC:-0}" = 1 ] && echo ON || echo OFF) \
        -DENABLE_COMMONCRYPTO=OFF -DENABLE_GNUTLS=OFF -DENABLE_MBEDTLS=OFF -DENABLE_OPENSSL=OFF \
        -DENABLE_WINDOWS_CRYPTO=OFF -DENABLE_BZIP2=OFF -DENABLE_LZMA=OFF -DENABLE_ZSTD=OFF -DBUILD_TOOLS=OFF \
        -DBUILD_REGRESS=OFF -DBUILD_OSSFUZZ=OFF -DBUILD_EXAMPLES=OFF -DBUILD_DOC=OFF -DLIBZIP_DO_INSTALL=OFF >/dev/null
    "$CMAKE" --build "$DEPS/libzip" -j8 >/dev/null
fi

FAILED=0
compile mbedtls -I"$TP/mbedtls/library" -- "$TP"/mbedtls/library/*.c
compile plist -I"$TP/libplist/libcnary/include" -DPACKAGE_VERSION='"2.8.0-henge"' -- \
    "$TP"/libplist/src/*.c "$TP"/libplist/libcnary/*.c
compile glue -DPACKAGE_VERSION='"1.3.3-henge"' -- "$TP"/libimobiledevice-glue/src/*.c
compile usbmuxdc -DPACKAGE_VERSION='"2.1.1-henge"' -DPACKAGE_STRING='"libusbmuxd"' -- "$TP"/libusbmuxd/src/*.c
compile imd -DHAVE_MBEDTLS -DPACKAGE_VERSION='"1.4.0-henge"' -DPACKAGE_STRING='"libimobiledevice"' \
    -I"$TP/libimobiledevice/src" -I"$TP/libimobiledevice/common" -- \
    "$TP"/libimobiledevice/src/*.c "$TP"/libimobiledevice/common/*.c
compile tatsu -DPACKAGE_VERSION='"1.0.5-henge"' -- "$TP"/libtatsu/src/*.c
compile irecv -DPACKAGE_VERSION='"1.3.1-henge"' -- "$TP"/libirecovery/src/libirecovery.c
compile muxd -DPACKAGE_NAME='"usbmuxd"' -DPACKAGE_VERSION='"1.1.1-henge"' -Dmain=usbmuxd_main -Dlog_level=usbmuxd_log_level -- \
    "$TP"/usbmuxd/src/*.c
compile idr -I"$TP/idevicerestore/src" -DIDEVICERESTORE_NOMAIN -DPACKAGE_NAME='"idevicerestore"' -DPACKAGE_VERSION='"1.0.0-henge"' -- \
    "$TP"/idevicerestore/src/*.c
rm -f "$OUT"/henge/*.o # always anew: they use the devices' headers, which nothing here watches
compile henge -std=c11 -I"$ROOT/core" -I"$ROOT/host" -I"$ROOT/devices" -I"$ROOT/android/compat" \
    -include "$ROOT/android/compat/apple_ext.h" -- "$ROOT/host/libusb_shim.c" "$ROOT/host/install.c"
compile hengecurl -std=c11 -- "$ROOT/android/host/curl_shim_android.c"
for j in "${JOBS[@]}"; do wait "$j" || FAILED=1; done
[ "$FAILED" = 0 ] || { echo "restore stack: some files failed" >&2; exit 1; }

rm -f "$BUILD/libhengerestore.a"
"$AR" rcs "$BUILD/libhengerestore.a" "${OBJS[@]}"
cp "$DEPS/libzip/lib/libzip.a" "$BUILD/libzip.a"
ls -la "$BUILD/libhengerestore.a" "$BUILD/libzip.a"
