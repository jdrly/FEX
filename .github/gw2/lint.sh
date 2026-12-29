#!/bin/bash
# gw2 (jdrly/gw2-on-mac#690): everything about this fork that Linux can check without a build.
# .github/workflows/lint.yml runs it on every pull request and push, and gw2.yml before it publishes.
#
# It needs git's history back to the base, origin/gw2-on-mac, zsh, shellcheck and Python's yaml. actionlint takes
# the workflows' own scripts through shellcheck. Without an actionlint on PATH it downloads one.
# compare.py's self-test needs the engine, so the build job runs that.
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
# FEX_BLOCKMAP_DIR's writer and file, which need nothing else of FEX. FEXUnixLib's own CMakeLists.txt
# sets no standard, and Apple's clang then takes C++17.
"${CXX:-c++}" -std=c++17 -O2 -Wall -Werror -c -o "$tmp/FEXUnixLib.o" Source/Windows/UnixLib/FEXUnixLib.cpp
"${CXX:-c++}" -std=c++20 -O2 -Wall -Werror -pthread -IFEXCore/include -IFEXCore/Source -ISource/Windows -o "$tmp/blockmap" \
  tests/gw2/native/blockmap.cpp FEXCore/Source/Utils/BlockMap.cpp "$tmp/FEXUnixLib.o"
mkdir "$tmp/blockmaps"
"$tmp/blockmap" "$tmp/blockmaps"
python3 -I .github/gw2/series.py
