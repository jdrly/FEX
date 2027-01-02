#!/bin/bash
# gw2 (jdrly/gw2-on-mac#690): everything about this fork that Linux can check without a build.
# .github/workflows/lint.yml runs it on every pull request and push, and gw2.yml before it publishes.
#
# It needs git's history back to the base, origin/gw2-on-mac, zsh, shellcheck and Python's yaml. actionlint takes
# the workflows' own scripts through shellcheck. Without an actionlint on PATH it downloads one.
# compare.py's self-test needs the engine, so the build job runs that. For its unixlib check a zig from PyPI
# has clang, macOS's headers and libc++. Without that version on PATH it downloads it, 100 MB.
set -euo pipefail
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

if ! command -v actionlint >/dev/null; then
  version=1.7.12
  curl -fsSL --retry 3 -o "$tmp/actionlint.tar.gz" \
    "https://github.com/rhysd/actionlint/releases/download/v$version/actionlint_${version}_linux_amd64.tar.gz"
  echo "8aca8db96f1b94770f1b0d72b6dddcb1ebb8123cb3712530b08cc387b349a3d8  $tmp/actionlint.tar.gz" | sha256sum -c
  tar -xzf "$tmp/actionlint.tar.gz" -C "$tmp" actionlint
  PATH=$tmp:$PATH
fi
zig=zig
zig_version=0.17.1
if [[ $(zig version 2>/dev/null) != "$zig_version" ]]; then
  curl -fsSL --retry 3 -o "$tmp/zig.whl" \
    "https://files.pythonhosted.org/packages/59/e3/2a34676370a11c36b7cd04ffb2439c1089c0530cf4b01408c77cf7f8d9c3/ziglang-$zig_version-py3-none-manylinux_2_12_x86_64.manylinux2010_x86_64.musllinux_1_1_x86_64.whl"
  echo "ea6cc5d87b033cf0aedfbc8f9549a908cae6c50ac31f1698188fa48a74524b54  $tmp/zig.whl" | sha256sum -c
  python3 -I -m zipfile -e "$tmp/zig.whl" "$tmp/zig"
  zig=$tmp/zig/ziglang/zig
  chmod +x "$zig"
fi

set -x
actionlint .depot/workflows/*.yml .github/workflows/*.yml
shellcheck .github/gw2/lint.sh
for f in .github/gw2/*.zsh tests/gw2/*.zsh; do zsh -n "$f"; done
python3 -I -X pycache_prefix="$tmp" -m py_compile .github/gw2/*.py tests/gw2/*.py
python3 -I .github/gw2/workflows.py
python3 -I .github/gw2/scope.py selftest
python3 -I .github/gw2/cache.py selftest
python3 -I .github/gw2/prune.py selftest
python3 -I .github/gw2/prune.py .github/gw2/protected-pins.txt </dev/null
tests/gw2/run-check.zsh
tests/gw2/scope-check.zsh
python3 -I .github/gw2/verify-arm64-asm.py --self-test "$zig"
python3 -I .github/gw2/verify-arm64-asm.py "$zig"
python3 -I .github/gw2/check-diskcache-version.py --self-test
python3 -I .github/gw2/check-diskcache-version.py
# FEX_BLOCKMAP_DIR's writer and file, which need nothing else of FEX. FEXUnixLib's own CMakeLists.txt sets C++17.
"${CXX:-c++}" -std=c++17 -O2 -Wall -Werror -c -o "$tmp/FEXUnixLib.o" Source/Windows/UnixLib/FEXUnixLib.cpp
"${CXX:-c++}" -std=c++20 -O2 -Wall -Werror -pthread -IFEXCore/include -IFEXCore/Source -ISource/Windows -o "$tmp/blockmap" \
  tests/gw2/native/blockmap.cpp FEXCore/Source/Utils/BlockMap.cpp "$tmp/FEXUnixLib.o"
mkdir "$tmp/blockmaps"
"$tmp/blockmap" "$tmp/blockmaps"
# What the unixlib imports on macOS. Apple's clang calls the unsized operator delete, and with that this
# object imports what Xcode's build of 361851d84d3 does.
ZIG_GLOBAL_CACHE_DIR=$tmp/zig-cache ZIG_LOCAL_CACHE_DIR=$tmp/zig-cache "$zig" c++ -target aarch64-macos.27.0 -std=c++17 \
  -O3 -DNDEBUG -fno-sized-deallocation -c -o "$tmp/unixlib-macos.o" Source/Windows/UnixLib/FEXUnixLib.cpp
python3 -I .github/gw2/compare.py unixlib "$tmp/unixlib-macos.o"
python3 -I .github/gw2/series.py
