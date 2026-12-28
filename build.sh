#!/bin/sh
# Builds out/version.dll on 64-bit Linux (or WSL). Needs git, curl, tar with xz, and sha256sum.
# The compiler, Lua and MinHook are fetched into deps/ the first time, always these versions, so the result is always the same file.
set -e
cd "$(dirname "$0")"

TC_VER=20261202
TC_NAME=llvm-mingw-$TC_VER-ucrt-ubuntu-22.04-x86_64
TC_SHA=a6e2251b0e80035795726afe6b8f5be7c095826ff28434188ce18c4b82f0802b
LUA_COMMIT=1ab3208a1fceb12fca8f24ba57d6e13c5bff15e3     # tag v5.4.7
MH_COMMIT=62f87f49aaa9bcf41484464fe08b584c9654bdc9      # not the newest: later commits change the hooks
DLL_SHA=0512b4a8d51d80d152bba11c7b2a0892c4c9a08451190da8184565176a2966d2 # the released version.dll of 1.0.8

mkdir -p deps obj/lua obj/mh out
if [ ! -d deps/$TC_NAME ]; then
  curl -fL -o deps/tc.tar.xz https://github.com/mstorsjo/llvm-mingw/releases/download/$TC_VER/$TC_NAME.tar.xz
  echo "$TC_SHA  deps/tc.tar.xz" | sha256sum -c -
  tar xf deps/tc.tar.xz -C deps
  rm deps/tc.tar.xz
fi
[ -d deps/lua ] || git clone -q https://github.com/lua/lua deps/lua
[ -d deps/minhook ] || git clone -q https://github.com/TsudaKageyu/minhook deps/minhook
git -C deps/lua checkout -q $LUA_COMMIT
git -C deps/minhook checkout -q $MH_COMMIT

BIN=deps/$TC_NAME/bin
CC=$BIN/x86_64-w64-mingw32-clang
LUA=deps/lua
MH=deps/minhook

# Lua, with file names in UTF-8 (src/utf8io.h)
rm -f obj/liblua.a obj/libminhook.a
for f in $LUA/*.c; do
  b=$(basename $f .c)
  case $b in lua|luac|onelua|ltests) continue;; esac
  inc=""
  case $b in liolib|loslib|lauxlib|loadlib) inc="-include src/utf8io.h";; esac
  $CC -O2 $inc -c -o obj/lua/$b.o $f
done
$BIN/llvm-ar rcs obj/liblua.a obj/lua/*.o

for f in $MH/src/buffer.c $MH/src/hook.c $MH/src/trampoline.c $MH/src/hde/hde64.c; do
  $CC -O2 -I$MH/include -c -o obj/mh/$(basename $f .c).o $f
done
$BIN/llvm-ar rcs obj/libminhook.a obj/mh/*.o

$BIN/x86_64-w64-mingw32-windres src/version.rc -O coff -o obj/version_res.o

# The order of the files matters for getting the same bytes. No time stamp is written.
$CC -O2 -Wall -Wextra -Wno-unused-parameter -fno-strict-aliasing -I$LUA -I$MH/include -I$MH/src -Isrc \
  -shared -o out/version.dll \
  src/boot.c src/files.c src/anchors.c src/engine.c src/engine_extra.c src/find.c src/props.c src/call.c \
  src/lua_ue.c src/lua_glob.c src/hooks.c src/detour.c src/fast.c src/sched.c src/alloc.c src/util.c src/utf8io.c \
  src/version.def obj/version_res.o obj/liblua.a obj/libminhook.a -luser32 \
  -Wl,--subsystem,windows -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va -Wl,--no-insert-timestamp -s

if echo "$DLL_SHA  out/version.dll" | sha256sum -c - >/dev/null 2>&1; then
  echo "out/version.dll is the released file, byte for byte"
else
  echo "out/version.dll was built. It differs from the released one, as it should when the source was changed"
fi
