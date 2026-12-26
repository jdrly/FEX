#!/bin/zsh
# gw2 (jdrly/gw2-on-mac#690): run.zsh starts and kills nothing outside CI unless the engine and the
# prefix are scratch ones that no other run has. Each of these runs has to be refused before
# it starts its engine, which here is a stand-in that says so.
emulate -L zsh
setopt err_exit pipe_fail no_unset
zmodload zsh/system

here=${0:A:h}
tmp=$(mktemp -d)
tmp=${tmp:A}
trap 'rm -rf "$tmp"' EXIT
for wine in "$tmp"/cache/fex/wine "$tmp"/installed; do
  mkdir -p "$wine/bin"
  print '#!/bin/sh\ntouch '"$tmp/started" >"$wine/bin/wine"
  cp "$wine/bin/wine" "$wine/bin/wineserver"
  chmod +x "$wine"/bin/*
done
ln -s "$tmp/installed" "$tmp/cache/fex/link"
: >"$tmp/cache/fex/wine/.gw2-test.lock"

integer failed=0
# refused <what> <words of the reason> <wine> <prefix> [<VAR=value>...]
refused() {
  local what=$1 why=$2 wine=$3 prefix=$4 out rc=0
  shift 4
  out=$(env -u GITHUB_ACTIONS GW2_TEST_ALLOW_KILL=1 GW2_ON_MAC_CACHE="$tmp/cache" "$@" \
    "$here/run.zsh" "$wine" "$prefix" case 5 passed "$tmp/case.exe" 2>&1) || rc=$?
  if [[ $rc == 2 && $out == *$why* && ! -e $tmp/started ]]; then
    print "ok    $what is refused"
  else
    print "FAIL  $what isn't refused (exit $rc): $out"
    rm -f "$tmp/started"
    failed+=1
  fi
}

cache=$tmp/cache/fex
refused "a run without my word" GW2_TEST_ALLOW_KILL $cache/wine $cache/prefix GW2_TEST_ALLOW_KILL=0
refused "a run without the cache" GW2_ON_MAC_CACHE $cache/wine $cache/prefix GW2_ON_MAC_CACHE=
refused "an installed engine" "$tmp/installed isn't under" $tmp/installed $cache/prefix
refused "a link to an installed engine" "$tmp/installed isn't under" $cache/link $cache/prefix
refused "a prefix elsewhere" "$tmp/bottle isn't under" $cache/wine $tmp/bottle
refused "a way out of the cache" "$tmp/installed isn't under" $cache/../../installed $cache/prefix
zsystem flock "$cache/wine/.gw2-test.lock"
refused "an engine another run has" "another run has" $cache/wine $cache/prefix
(( failed == 0 ))
