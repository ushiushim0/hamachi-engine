#!/bin/bash
# The quick test, in a minute: the engine's own tests, then short pieces of a real macOS run ("scenes",
# tests/scene.c) with this tree's engine and an older one in turn. Same results? How many cycles? No boot, no login,
# no desktop that has to calm down. What it cannot see (CPUs at the same time, GPU, video decoder, disk, memory
# pressure, heat) takes a whole Mac: docs/NEXT-ENGINE.md, "Quick and full".
#
#   android/quick.sh [commit]               this tree against that commit (HEAD); "-": no comparison
#   android/quick.sh cut <name> [n]         a new scene of the Mac suspended in the app right now, n exceptions at most
#   android/quick.sh where <scene> [commit] the first exception at which the two engines part
#   android/quick.sh profile                what ran how often in the scenes, for the compiler: android/engine.profdata
#
# TESTS=0 leaves the engine's tests out, SCENES="a b" names the scenes, ROUNDS=2 WARM=5 how often, CORE=40 the CPU
# (taskset's mask), ENVN / ENVO switches for the new / the old engine ("HV_X=1 HV_Y=2"), OLD=<dir> a build to compare
# with. ADB, NDK as usual. Scenes hold macOS's and the Mac's memory: they stay on the phone ($H/scenes).
export MSYS_NO_PATHCONV=1
cd "$(dirname "$0")/.." || exit 1
ROOT=$(pwd -W 2>/dev/null || pwd); NDK=${NDK:-$ROOT/../toolchain/android-ndk-r28c}; PKG=${PKG:-dev.hayate.android}
ADB=${ADB:-$(ls "$ROOT"/../toolchain/platform-tools/adb* 2>/dev/null | grep -E 'adb(\.exe)?$' || echo adb)}
MAKE=$(ls "$NDK"/prebuilt/*/bin/make* | head -1); H=${H:-/data/local/tmp/hayate}; B=build/quick; PY="python -I $ROOT/android/quick.py"
ALL="classify operands emulate jit mem mmu ahead memfast exc devices xhci vt state"
build() { # <dir> <targets>
    (cd "$1" && shift && mkdir -p build && "$MAKE" -j6 -f android/Makefile NDK="$NDK" MBEDTLS="$ROOT/third_party/mbedtls" B=$B "$@" > build/quick-build.log 2>&1) && return
    grep -E "error|Error|No rule" "$1/build/quick-build.log" | head -20; echo "$1 does not build"; exit 1
}
old() { # <commit>: its engine, with this tree's scene tool, built once
    [ -n "$OLD" ] && return
    c=$(git rev-parse --short "$1") || exit 1; OLD=build/old/$c
    [ -f $OLD/android/Makefile ] || { mkdir -p $OLD && git archive "$c" | tar -x -C $OLD || exit 1; }
    $PY hooks . $OLD || exit 1; build $OLD $B/scene
}
t0=$(date +%s)
# A Mac running in the app: somebody is using it, and the two would take each other's CPU and memory (FORCE=1: all the same)
[ -z "$FORCE" ] && [ -n "$("$ADB" shell pidof "$PKG:vm" | tr -d '\r')" ] && { echo "a Mac is running on the phone: not now"; exit 3; }

if [ "$1" = cut ]; then
    [ -n "$2" ] || { sed -n 7,11p "$0"; exit 2; }
    build . $B/scene; "$ADB" push $B/scene $H/ > /dev/null 2>&1 || exit 1
    S=${STATE:-machines/Mac/suspended.state}; F="cd files && ./scene cut $S scene.out ${3:-60000} 2>&1"
    "$ADB" shell "mkdir -p $H/scenes; cat $H/scene | run-as $PKG sh -c 'cat > files/scene; chmod 700 files/scene'; run-as $PKG sh -c '$F'
        run-as $PKG sh -c 'cat files/scene.out 2>/dev/null' > $H/scenes/$2; run-as $PKG rm -f files/scene files/scene.out; [ -s $H/scenes/$2 ] || rm -f $H/scenes/$2; ls -l $H/scenes" | tr -d '\r'
    exit
fi
if [ "$1" = where ]; then
    build . $B/scene; old "${3:-HEAD}"; "$ADB" push $B/scene $H/scene.new > /dev/null 2>&1 && "$ADB" push $OLD/$B/scene $H/scene.old > /dev/null 2>&1 || exit 1
    "$ADB" shell "cd $H; chmod 755 scene.*; for v in old new; do E='$ENVN'; [ \$v = old ] && E='$ENVO'; env \$E HV_SCENE_TRAIL=trail.\$v ./scene.\$v run scenes/$2 -n 0 -q; done; ./scene.new where trail.old trail.new; rm -f trail.*" | tr -d '\r'
    exit
fi

if [ "$1" = profile ]; then # after larger changes to the engine; the file goes with the change
    LL=$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin); P=build/profile; mkdir -p $P/raw; B=$P
    build . PROFILE= CC="$(ls "$LL"/clang{,.exe} 2>/dev/null | head -1) --target=aarch64-linux-android31 -fprofile-instr-generate" $P/scene
    "$ADB" push $P/scene $H/scene.prof > /dev/null 2>&1 || exit 1
    "$ADB" shell "cd $H; chmod 755 scene.prof; rm -rf prof; mkdir prof; for s in ${SCENES:-\$(ls scenes)}; do LLVM_PROFILE_FILE=prof/\$s ./scene.prof run scenes/\$s -n 1 -q & done; wait" | tr -d '\r'
    rm -f $P/raw/*; "$ADB" pull $H/prof/. $P/raw > /dev/null 2>&1; "$ADB" shell "rm -rf $H/prof $H/scene.prof"
    "$LL"/llvm-profdata merge -sparse -o android/engine.profdata $P/raw/* || exit 1 # sparse: what the scenes never reach is built as usual, not as cold
    ls -l android/engine.profdata; exit
fi

[ "${TESTS:-1}" = 0 ] && ALL=
build . $B/scene $(for t in $ALL; do echo $B/test_$t; done); [ "$1" = - ] || old "${1:-HEAD}"
"$ADB" shell "mkdir -p $H/tt $H/scenes" || exit 1
for t in $ALL; do "$ADB" push $B/test_$t $H/ > /dev/null 2>&1 || exit 1; done
"$ADB" push $B/scene $H/scene.new > /dev/null 2>&1 || exit 1; V=new; [ -n "$OLD" ] && { "$ADB" push $OLD/$B/scene $H/scene.old > /dev/null 2>&1 || exit 1; V="old new"; }
t1=$(date +%s); bad=0
if [ -n "$ALL" ]; then # side by side, but for the one that looks at milliseconds
    "$ADB" shell "cd $H; chmod 755 test_*
        one() { mkdir -p tt/\$1; (cd tt/\$1; timeout 100 ../../test_\$1 > out.txt 2>&1; r=\$?; echo \"\$r \$1: \$(tail -1 out.txt)\"; [ \$r = 0 ] || grep -a FAIL out.txt | head -5); }
        one xhci; for t in ${ALL/xhci/}; do one \$t & done; wait" | tr -d '\r' > build/quick-tests.txt
    n=$(grep -c "^0 " build/quick-tests.txt); echo "engine tests: $n of $(echo $ALL | wc -w) good"; [ "$n" = "$(echo $ALL | wc -w)" ] || { grep -v "^0 " build/quick-tests.txt; bad=1; }
fi
t2=$(date +%s)
"$ADB" shell "cd $H; chmod 755 scene.*; for r in \$(seq 1 ${ROUNDS:-2}); do for s in ${SCENES:-\$(ls scenes)}; do for v in $V; do E='$ENVN'; [ \$v = old ] && E='$ENVO'; { env \$E taskset ${CORE:-40} ./scene.\$v run scenes/\$s -n ${WARM:-5} -q 2>&1; r=\$?; [ \$r -gt 1 ] && echo \"\$s DIED \$r\"; } | sed \"s/^/\$v /\"; done; done; done" | tr -d '\r' > build/quick-scenes.txt
$PY table build/quick-scenes.txt || bad=1
t3=$(date +%s); echo "$((t3-t0)) s: building $((t1-t0)), tests $((t2-t1)), scenes $((t3-t2))"; exit $bad
