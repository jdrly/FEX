#!/bin/zsh
# gw2 (jdrly/gw2-on-mac#109): build FEX's four files the way Mach9 0.4.0's CI built the engine's
# (athei/mach9 at v0.4.0: bin/build-fex.sh, bin/lib/profile.sh, bin/build-wine.sh, the strip in
# bin/bundle-wine.sh; the log of the run that compiled them is athei/mach9 run 43865773931). Their
# FEX build is 0.3.1's: v0.4.0 only lets FEX_REF override fex-src.ref.
#
#   fex.zsh checkout <commit>       move $SRC to <commit>, every submodule at its recorded commit
#   fex.zsh build <dist> [<version>] configure and build the three trees in $BUILD, install each
#                                   into a scratch prefix as Mach9 does, and put the four files in
#                                   <dist>: aarch64-windows/ and aarch64-unix/ as the engine has
#                                   them (the DLLs through llvm-strip --strip-all), unstripped/ the
#                                   two DLLs as linked. Both DLLs have to say <version>, or without
#                                   it FEX-<tag>-<n>-g<the commit's first 7 digits>.
#   fex.zsh record <dir>            ninja's dependency records, link inputs and compile commands of
#                                   the three trees into <dir>, for compare.py record
#   fex.zsh saved <dir> <identity file> <engine> <strict | structural> <report>
#                                   whether <dir>, sealed by cache.py, is the build of the engine's
#                                   commit this run would make: cache.py check, compare.py baseline
#                                   against the engine's files again, and the same report as then.
#                                   The new report goes to <report>. Exits 1 when it isn't.
#   fex.zsh notices <file>          the licences of what the four files are built from, besides
#                                   FEX's own: every directory under External/ whose files an
#                                   object of theirs includes or links, as $RECORD says
#   fex.zsh programs <dir> <c file>...
#                                   the test stage's programs into <dir>: Mach9's smoke/fex.c
#                                   (athei/mach9 at $MACH9_COMMIT, by $FEX_SMOKE_SHA256), the same
#                                   for FEX_SUSPENDWITHOUTPOLL as fexnopoll.exe, and each <c file>
#                                   for Win64 x86_64, and fexstats natively against $SRC's headers
#   fex.zsh engines <tarball> <fex> <own> <mine>
#                                   Mach9's release (by $MACH9_SHA256) unpacked into <own>, and a
#                                   copy of it in <mine> with <fex>'s ARM64EC half. The app installs
#                                   that half only; the WoW64 half stays the engine's.
#
# $SRC and $BUILD are the engine's own paths. Mach9 compiled through ccache with CCACHE_BASEDIR
# set to its checkout's parent, so the compiler saw paths relative to the tree
# (../../../src-fex/…), and those reach the objects. $MINGW_DIR is llvm-mingw, where Mach9's CI
# put it. The configure arguments are build-fex.sh's.
#
# On my own Mac (docs/gw2/adr/0028) GW2_ON_MAC_CACHE=<the shared host cache> changes what the three
# default to: $SRC is the checkout this script is in, $BUILD is fex/build/<that checkout's name> in
# the cache, and $MINGW_DIR is fex/llvm-mingw-<version> there, with the workflow's version. Any of
# them set in the environment wins. A dev build then is
#   GW2_ON_MAC_CACHE=~/.cache/gw2-on-mac .github/gw2/fex.zsh build <dist>
# of the commit checked out, with its submodules. Its paths aren't Mach9's, so its objects can't be
# compared with the engine's: it is for testing and is never published.
emulate -L zsh
setopt err_exit pipe_fail no_unset extended_glob

here=${0:A:h}
if [[ -n ${GW2_ON_MAC_CACHE:-} ]]; then
  : ${SRC:=${here:h:h}}
  : ${BUILD:=$GW2_ON_MAC_CACHE/fex/build/${SRC:A:t}}
  : ${MINGW_DIR:=$GW2_ON_MAC_CACHE/fex/llvm-mingw-$(sed -n 's/^  LLVM_MINGW_VERSION: "\(.*\)"$/\1/p' "$here/../../.depot/workflows/gw2.yml")}
fi
: ${SRC:=/Users/runner/work/mach9/mach9/src-fex} ${BUILD:=/Users/runner/work/mach9/mach9/build/fex}
: ${MINGW_DIR:=/Users/runner/llvm-mingw}
trees=(wow64 arm64ec unixlib)
# the CMake targets of the four files, by tree
typeset -A targets=(wow64 wow64fex arm64ec arm64ecfex unixlib 'wow64fex_unixlib arm64ecfex_unixlib')

# what profile.sh and build-wine.sh set before build-fex.sh runs: the floor, llvm-mingw appended
# (its bin/ has an unprefixed clang that mustn't stand in for Apple's), and optional ccache
# (jdrly/gw2-on-mac#501). CCACHE_BASEDIR stays ${SRC:h} so Mach9's relative paths reach the objects
# byte-identically for compare.py; CCACHE_NOHASHDIR is harmless without -g and set for parity with
# the other gw2-on-mac builds. FEX enables no CMake PCH (cmake_minimum_required 3.14, no
# target_precompile_headers), so CMAKE_DISABLE_PRECOMPILE_HEADERS is unnecessary and Mach9's
# configure flags stay untouched.
export MACOSX_DEPLOYMENT_TARGET=27.0
path+=("$MINGW_DIR/bin")
if ccache=$(command -v ccache); then
  export CCACHE_DIR="${CCACHE_DIR:-${GW2_ON_MAC_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/gw2-on-mac}/ccache}"
  export CCACHE_MAXSIZE="${CCACHE_MAXSIZE:-10G}"
  export CCACHE_BASEDIR=${SRC:h}
  export CCACHE_NOHASHDIR=true
  export CCACHE_COMPILERCHECK="string:cc=$(/usr/bin/clang --version 2>/dev/null | head -n 1) mingw=$("$MINGW_DIR/bin/clang" --version 2>/dev/null | head -n 1)"
  launcher=(-DCMAKE_C_COMPILER_LAUNCHER="$ccache" -DCMAKE_CXX_COMPILER_LAUNCHER="$ccache")
else
  launcher=()
fi

checkout() {
  git -C "$SRC" checkout --quiet --detach "$1"
  # one commit of each, eight at a time: the full histories took 86 to 97 s of every run
  # (jdrly/gw2-on-mac#231). GitHub serves a commit by its id, so a recorded commit that isn't a
  # branch's tip still comes.
  git -C "$SRC" submodule update --init --recursive --depth 1 --jobs 8
  # a leading '+', '-' or 'U': a submodule not at the recorded commit, not checked out, or in conflict
  if git -C "$SRC" submodule status --recursive | grep '^[-+U]'; then
    print -u2 "::error::the submodules aren't at $1's commits"
    exit 1
  fi
  print "$(git -C "$SRC" rev-parse HEAD): $(git -C "$SRC" describe --abbrev=7)"
}

configure() {
  local target triple
  [[ -x $MINGW_DIR/bin/clang ]] ||
    { print -u2 "::error::no llvm-mingw in $MINGW_DIR: unpack its ucrt-macos-universal release there"; exit 1 }
  (( ${#launcher} )) ||
    print -u2 "::warning::ccache not on PATH: building without it, so CCACHE_BASEDIR's relative paths are lost and the objects won't match the engine's"
  for target in wow64 arm64ec; do
    case $target in
      wow64) triple=aarch64-w64-mingw32 ;;
      arm64ec) triple=arm64ec-w64-mingw32 ;;
    esac
    cmake -S "$SRC" -B "$BUILD/$target" -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_TOOLCHAIN_FILE="$SRC/Data/CMake/toolchain_mingw.cmake" \
      -DMINGW_TRIPLE=$triple \
      -DCMAKE_INSTALL_LIBDIR=lib/wine/aarch64-windows \
      -DENABLE_LTO=False -DENABLE_ASSERTIONS=False -DENABLE_JEMALLOC_GLIBC_ALLOC=False \
      -DBUILD_TESTING=False -DTUNE_ARCH=generic -DTUNE_CPU=none -DRANGES_NATIVE=OFF \
      -DENABLE_CCACHE=OFF "${launcher[@]}"
  done
  cmake -S "$SRC/Source/Windows/UnixLib" -B "$BUILD/unixlib" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=/usr/bin/clang -DCMAKE_CXX_COMPILER=/usr/bin/clang++ \
    -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=27.0 \
    -DCMAKE_INSTALL_LIBDIR=lib/wine/aarch64-unix \
    "${launcher[@]}"
}

build() {
  local dist=$1 want=${2:-} commit t f found install=$BUILD/install
  commit=$(git -C "$SRC" rev-parse HEAD)
  # every time: CMake runs git describe when it configures, and the version goes into the files
  configure
  for t in $trees; do cmake --build "$BUILD/$t"; done
  rm -rf "$install" "$dist"
  # DESTDIR, since FEX installs its data to /usr/local too, which on my Mac takes root
  for t in $trees; do DESTDIR=$install cmake --install "$BUILD/$t" --prefix / >/dev/null; done
  mkdir -p "$dist"/{aarch64-windows,aarch64-unix,unstripped}
  for f in libwow64fex libarm64ecfex; do
    cp "$install/lib/wine/aarch64-windows/$f.dll" "$dist/unstripped/"
    "$MINGW_DIR/bin/llvm-strip" --strip-all -o "$dist/aarch64-windows/$f.dll" "$dist/unstripped/$f.dll"
    # bundle-wine.sh refuses a strip that loses Wine's builtin marker (grep without -q, which
    # could end the pipe early and fail it under pipe_fail)
    head -c 128 "$dist/aarch64-windows/$f.dll" | grep -a "Wine builtin DLL" >/dev/null ||
      { print -u2 "::error::$f.dll lost Wine's builtin marker in the strip"; exit 1 }
    cp "$install/lib/wine/aarch64-unix/$f.so" "$dist/aarch64-unix/"
  done
  rm -rf "$install"
  # FEX's version, from git describe (CMakeLists.txt, GIT_DESCRIBE_STRING), in both DLLs. Only
  # the whole form: the engine's files also hold an unrelated "FEX-26104".
  for f in "$dist"/aarch64-windows/*.dll; do
    found=(${(f)"$(LC_ALL=C grep -aoE 'FEX-[0-9]+(\.[0-9]+)?-[0-9]+-g[0-9a-f]{7,}' "$f" | sort -u || true)"})
    if [[ -n $want ]]; then
      [[ ${#found} == 1 && $found[1] == "$want" ]] ||
        { print -u2 "::error::${f:t} says ${found:-no version}, not $want"; exit 1 }
    else
      [[ ${#found} == 1 && $found[1] == FEX-*-g${commit[1,7]} ]] ||
        { print -u2 "::error::${f:t} says ${found:-no version}, not FEX-<tag>-<n>-g${commit[1,7]}"; exit 1 }
    fi
    print "${f:t} says $found[1], for $commit"
  done
  ls -lR "$dist"
}

record() {
  local dir=$1 t
  mkdir -p "$dir"
  for t in $trees; do
    ninja -C "$BUILD/$t" -t deps >"$dir/$t.deps"
    ninja -C "$BUILD/$t" -t inputs ${=targets[$t]} >"$dir/$t.inputs"
    ninja -C "$BUILD/$t" -t compdb >"$dir/$t.compdb.json"
  done
}

saved() {
  local dir=$1 identity=$2 engine=$3 gate=$4 report=$5
  python3 -I "$here/cache.py" check "$dir" "$identity" || return 1
  if ! python3 -I "$here/compare.py" baseline "$dir/files" "$engine" "$gate" >"$report"; then
    cat "$report"
    return 1
  fi
  diff "$dir/baseline.md" "$report"
}

notices() {
  local out=$1 names name dir lic url commit
  : ${RECORD:?the record directory of compare.py record}
  # the directories under External/ that an object's inputs name (headers count: they carry code)
  names=(${(f)"$(python3 -I -c '
import json, sys
rec = json.load(open(sys.argv[1]))
names = set()
for objs in rec["trees"].values():
    for o in objs.values():
        for i in o["inputs"]:
            p = i.split(":", 1)[1].split("/")
            if i.startswith("src:") and p[0] == "External" and len(p) > 2:
                names.add(p[1])
print("\n".join(sorted(names)))' "$RECORD/record.json")"})
  (( ${#names} )) || { print -u2 "::error::no External/ directory among the objects' inputs"; exit 1 }
  {
    print "FEX's four files are built from FEX (LICENSE, MIT) and the code below, which they"
    print "include or link statically. Each one's licence follows, as it is in FEX's tree at"
    print "$(git -C "$SRC" rev-parse HEAD)."
    for name in $names; do
      dir=$SRC/External/$name
      url=$(git -C "$SRC" config -f .gitmodules --get "submodule.External/$name.url" 2>/dev/null || true)
      commit=$(git -C "$SRC" ls-tree HEAD "External/$name" | awk '$2 == "commit" { print $3 }')
      print "\n================================================================================"
      if [[ -n $url ]]; then
        print "External/$name ($url${commit:+ at $commit})"
      else
        print "External/$name, in FEX's tree"
      fi
      print "================================================================================\n"
      lic=($dir/(#i)(licen[cCsS]e|copying)*(N.))
      if (( ${#lic} )); then
        cat $lic[1]
      elif [[ -f $dir/src/extF80_add.c ]]; then
        # SoftFloat 3e: FEX's copy has no licence file; each source file starts with it
        sed -n '1,/^=*\*\/$/p' "$dir/src/extF80_add.c"
      else
        print "No licence file in FEX's tree."
        print "::warning::External/$name has no licence file" >&2
      fi
    done
  } >"$out"
  print "${(j:, :)names}"
}

programs() {
  local dir=$1 c cc=$MINGW_DIR/bin/x86_64-w64-mingw32-clang
  shift
  mkdir -p "$dir"
  curl -fsSL --retry 3 -o "$dir/fex.c" "https://raw.githubusercontent.com/athei/mach9/$MACH9_COMMIT/smoke/fex.c"
  print "$FEX_SMOKE_SHA256  $dir/fex.c" | shasum -a 256 -c
  # as Mach9's check_fex_runs builds it
  "$cc" -O2 -o "$dir/fex.exe" "$dir/fex.c" -lws2_32
  # Its suspend_entry takes only the first instruction of a piece of code for a place where a thread can stop. With
  # FEX_SUSPENDWITHOUTPOLL that is every start of a block in it, so here any address in the piece whose values the
  # thread has will do (jdrly/gw2-on-mac#731).
  sed 's/(pc != pieces\[n\] && !(pc == round && !n)/((pc < pieces[n] || (n + 1 < RING_PIECES \&\& pc >= pieces[n + 1])) \&\& !(pc >= round \&\& pc < ret \&\& !n)/' \
    "$dir/fex.c" >"$dir/fexnopoll.c"
  ! cmp -s "$dir/fex.c" "$dir/fexnopoll.c" || { print -u2 "::error::suspend_entry's check isn't where it was in smoke/fex.c"; exit 1 }
  "$cc" -O2 -o "$dir/fexnopoll.exe" "$dir/fexnopoll.c" -lws2_32
  for c in "$@"; do "$cc" -O2 -Wall -Werror -o "$dir/${c:t:r}.exe" "$c"; done
  # FEX's arm64 path in SHMStats.h; CMake sets ARCHITECTURE_arm64 for FEX's own builds
  /usr/bin/clang++ -std=c++20 -O2 -Wall -Werror -DARCHITECTURE_arm64 -o "$dir/fexstats" "$SRC/tests/gw2/native/fexstats.cpp" \
    -I"$SRC/FEXCore/include" -I"$SRC/Source"
}

engines() {
  local tarball=$1 fex=$2 own=$3 mine=$4 w=$4/wine/lib/wine
  print "$MACH9_SHA256  $tarball" | shasum -a 256 -c
  mkdir -p "$own"
  tar -xf "$tarball" -C "$own"
  # APFS clones, so the copy is free
  cp -Rc "$own" "$mine"
  install -m 755 "$fex/aarch64-windows/libarm64ecfex.dll" "$w/aarch64-windows/libarm64ecfex.dll"
  install -m 755 "$fex/aarch64-windows/libarm64ecfex.dll" "$w/aarch64-windows/xtajit64.dll"
  install -m 755 "$fex/aarch64-unix/libarm64ecfex.so" "$w/aarch64-unix/libarm64ecfex.so"
  xattr -drs com.apple.quarantine "$own" "$mine"
}

case ${1:-}:$# in
  checkout:2 | build:2 | build:3 | record:2 | saved:6 | notices:2 | programs:<2-> | engines:5) "$@" ;;
  *) print -u2 "usage: fex.zsh checkout <commit> | build <dist> [<version>] | record <dir> | saved <dir> <identity file> <engine> <gate> <report> | notices <file> | programs <dir> <c file>... | engines <tarball> <fex> <own> <mine>"; exit 2 ;;
esac
