#!/bin/zsh
# gw2 (jdrly/gw2-on-mac#572): which cases each scope and lane of engine.zsh runs, checked without an
# engine. It runs engine.zsh and cases.zsh as they are beside a stand-in for run.zsh that starts
# nothing and only writes down its case, so every case fails there and only the list counts. It runs
# anywhere zsh and python3 do, and takes a few seconds.
#
#   scope-check.zsh          the checks; exits 1 when one fails
#   scope-check.zsh --list [<FEX_* name>...]   the short list's cases, with those switches touched
emulate -L zsh
setopt err_exit pipe_fail no_unset extended_glob

here=${0:A:h}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/stage" "$tmp/bin" "$tmp/tests"
cp "$here"/{engine.zsh,cases.zsh,codebuf_check.py} "$tmp/stage/"
# one line a case: <engine>/<label> <program> <VAR=value>...
cat >"$tmp/stage/run.zsh" <<'STUB'
#!/bin/zsh
wine=$1 prefix=$2 label=$3 exe=$6
shift 6
print -r -- "${wine:t}/$label ${exe:t} ${(j: :)@}${GW2_TEST_READER:+ reader}" >>"$GW2_SCOPE_CHECK_LIST"
mkdir -p "$prefix"
# the checks of tsocalls.exe read on only when its log names a thread and a read has it
print -l "gw2 test tsocalls: "{native,close,qpc}" thread 1" >"$prefix/$label.log"
[[ -z ${GW2_TEST_READER:-} ]] || print "thread 1: none" >"$prefix/$label.reader.1"
print "ok    $label, a stand-in"
STUB
# GitHub's runner is a virtual machine, which one case asks for
print '#!/bin/sh\necho 1' >"$tmp/bin/sysctl"
chmod +x "$tmp/stage/run.zsh" "$tmp/bin/sysctl"

# stage <name> <VAR=value>...: engine.zsh with those variables, its cases sorted in $tmp/<name>. It
# has to reach the table at its end.
stage() {
  local name=$1
  shift
  : >"$tmp/$name.list"
  env -u GW2_LANE -u GW2_SCOPE -u GW2_SWITCHES PATH="$tmp/bin:$PATH" GW2_SCOPE_CHECK_LIST="$tmp/$name.list" \
    GW2_APFLG_WINE="$tmp/mine-apflg" "$@" "$tmp/stage/engine.zsh" "$tmp/engine" "$tmp/mine" "$tmp/tests" "$tmp/work-$name" v1 v2 \
    >"$tmp/$name.out" 2>&1 || true
  if ! grep '^### Cases' "$tmp/$name.out" >/dev/null; then
    print "FAIL  $name: engine.zsh stopped halfway:"
    tail -n 5 "$tmp/$name.out"
    return 1
  fi
  # two cases name a file in the work directory
  sed "s/work-$name/work/" "$tmp/$name.list" | LC_ALL=C sort >"$tmp/$name"
}

# stages <line>...: stage with each line's words, four at a time
stages() {
  local line pid
  local -a pids
  integer bad=0
  while (( $# )); do
    pids=()
    for line in "${@[1,4]}"; do
      stage ${(Q)${(z)line}} &
      pids+=($!)
    done
    shift $(( $# < 4 ? $# : 4 ))
    for pid in $pids; do wait $pid || bad=1; done
  done
  (( ! bad )) || exit 1
}

if [[ ${1:-} == --list ]]; then
  shift
  stage fast GW2_SCOPE=fast GW2_SWITCHES="$*"
  cat "$tmp/fast"
  exit 0
fi
(( $# == 0 )) || { print -u2 "usage: scope-check.zsh [--list [<FEX_* name>...]]"; exit 2 }

integer failed=0
# same <what> <got> <want>, each a file
same() {
  if diff "$2" "$3" >"$tmp/diff"; then
    print "ok    $1"
  else
    print "FAIL  $1:"
    sed 's/^/      /' "$tmp/diff"
    failed+=1
  fi
}

touched=(FEX_COPYPROP FEX_DYNAMICL1CACHE FEX_HARDWARETSOSYSCALLS FEX_INLINECALLS FEX_PROFILESTATS)
stages unset "full GW2_SCOPE=full GW2_SWITCHES=FEX_COPYPROP" "full-long GW2_LANE=long" "full-short GW2_LANE=short" \
  "fast GW2_SCOPE=fast" "fast-long GW2_SCOPE=fast GW2_LANE=long" "fast-short GW2_SCOPE=fast GW2_LANE=short" \
  "${(@)touched/(#m)*/$MATCH GW2_SCOPE=fast 'GW2_SWITCHES=FEX_NONE $MATCH'}"

same "without GW2_SCOPE every case runs, $(wc -l <"$tmp/full" | tr -d ' ') of them" "$tmp/unset" "$tmp/full"
# smoke-log runs under my FEX in both lanes, and run.zsh ends every process of its engine, so no
# other engine may be in two
same "the two lanes are every case" <(LC_ALL=C sort -u "$tmp/full-long" "$tmp/full-short") "$tmp/full"
same "and only smoke-log runs in both" <(LC_ALL=C comm -12 "$tmp/full-long" "$tmp/full-short" | cut -d' ' -f1) <(print mine/smoke-log)
same "the engine with my Wine's ntdll.so is in the short lane only" <(grep '^mine-apflg/' "$tmp/full-long" || true) /dev/null

same "the short list has no case of its own" <(LC_ALL=C comm -23 "$tmp/fast" "$tmp/full") /dev/null
same "it runs under my FEX only" <(grep -vE '^mine(-apflg)?/' "$tmp/fast" || true) /dev/null
same "its two lanes are the short list" <(LC_ALL=C sort -u "$tmp/fast-long" "$tmp/fast-short") "$tmp/fast"
same "its long lane is one run of each long program, and all of apflg.exe and avx.exe" <(cut -d' ' -f1 "$tmp/fast-long") \
  <({ print -l mine/codebuf-unset mine/counters mine/smoke-log; grep -E ' (apflg|avx)\.exe' "$tmp/fast" | cut -d' ' -f1; } | LC_ALL=C sort)
same "the engine with my Wine's ntdll.so is in that lane only" <(grep '^mine-apflg/' "$tmp/fast-short" || true) /dev/null
same "it has Mach9's smoke program in both modes and with the log, and the log tsocalls.exe's checks read" \
  <(grep ' fex\.exe' "$tmp/fast" | cut -d' ' -f1) \
  <(print -l mine/smoke-default mine/smoke-log mine/smoke-smcchecks-full mine/smoke-tso-keep-log)
same "it has a case of every program but fexnopoll.exe, hang.exe and tsoqueue.exe" \
  <(LC_ALL=C comm -13 <(cut -d' ' -f2 "$tmp/fast" | LC_ALL=C sort -u) <(cut -d' ' -f2 "$tmp/full" | LC_ALL=C sort -u)) \
  <(print -l fexnopoll.exe hang.exe tsoqueue.exe)

# a touched switch brings every case that sets it, and no other
for name in $touched; do
  # stats sets FEX_PROFILESTATS for each case with a reader
  pattern=" $name="
  [[ $name != FEX_PROFILESTATS ]] || pattern=" $name=| reader\$"
  grep '^mine' "$tmp/full" | grep -E "$pattern" >"$tmp/set"
  same "with $name touched, the short list and the $(wc -l <"$tmp/set" | tr -d ' ') cases that set it" \
    "$tmp/$name" <(LC_ALL=C sort -u "$tmp/fast" "$tmp/set")
done

rc=0
GW2_SCOPE=quick "$here/engine.zsh" a b c d e f >/dev/null 2>&1 || rc=$?
same "another GW2_SCOPE is refused" <(print $rc) <(print 2)

print
if (( failed )); then print "failed: $failed"; else print "all checks passed"; fi
(( failed == 0 ))
