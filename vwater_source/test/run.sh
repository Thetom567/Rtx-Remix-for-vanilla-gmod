#!/bin/sh
# Builds the module and its tests with zig (python3 -m ziglang) and runs them under Wine.
#     test/run.sh <build folder>      (from native/; needs wine64 and xvfb)
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
out=$(mkdir -p "$1" && cd "$1" && pwd)
cc="python3 -m ziglang c++ -target x86_64-windows-gnu -std=c++17 -O2 -static"
cd "$here"
$cc -ffast-math -c wavesim.cpp -o "$out/wavesim.o"   # (nothing else: the input checks need NaN to exist)
$cc -Wall -Wextra -Wno-unused-parameter -shared -s -Iinclude module.cpp water.cpp render.cpp device.cpp "$out/wavesim.o" -o "$out/gmcl_vwater_win64.dll" -ld3d9 -luser32
$cc -Wall test/harness.cpp water.cpp render.cpp device.cpp "$out/wavesim.o" -o "$out/harness.exe" -ld3d9 -luser32
$cc -Wall test/foam.cpp "$out/wavesim.o" -o "$out/foam.exe"
$cc -Wall test/depth.cpp water.cpp "$out/wavesim.o" -o "$out/depth.exe"
$cc -Wall test/float.cpp water.cpp "$out/wavesim.o" -o "$out/float.exe"
$cc -Wall test/view.cpp water.cpp "$out/wavesim.o" -o "$out/view.exe"
$cc -shared test/fake_materialsystem.cpp test/fake_materialsystem.s -o "$out/materialsystem.dll"
$cc -shared test/fake_shaderapi.cpp -o "$out/shaderapidx9.dll"
$cc -shared test/fake_shaderapi.cpp -o "$out/shaderapidx12.dll"   # (what -shaderapi shaderapidx12 loads instead)
$cc -Wall -Wno-unused-function -Iinclude test/moduletest.cpp -o "$out/moduletest.exe" -ld3d9 -luser32
cd "$out"
Xvfb :77 -screen 0 1920x1080x24 >/dev/null 2>&1 &
x=$!
trap 'kill $x 2>/dev/null' EXIT
sleep 1
status=0
for t in foam depth float view harness moduletest moduletest12; do
	echo "== $t"
	exe=$t; arg=
	if [ "$t" = moduletest12 ]; then exe=moduletest; arg=shaderapidx12; fi   # the same program, on the DirectX 12 shaderapi
	# a clean environment: inherited variables make Wine crash in some shells
	env -i HOME="$HOME" PATH=/usr/bin:/bin DISPLAY=:77 WINEPREFIX="${WINEPREFIX:-$HOME/.wine}" WINEDEBUG="${WINEDEBUG:--all}" \
		timeout 200 /usr/lib/wine/wine64 $exe.exe . $arg > $t.log 2>&1 || true
	grep -v -e 'X connection' -e '^Killed' $t.log || true
	# judged by its own verdict: Wine now and then kills a process whose Direct3D teardown is slow
	grep -q '^PASSED' $t.log || status=1
done
exit $status
