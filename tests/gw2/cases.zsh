# gw2 (jdrly/gw2-on-mac#109): the test stage's cases, run under the engine's FEX and under mine by
# tests/gw2/engine.zsh, which says what check, stats and report do. A new test is a program
# (tests/gw2/<name>.c, built for Win64 x86_64 as <name>.exe) and a line here. An ordinary pull request
# runs a short list of these (engine.zsh, GW2_SCOPE); a case that runs run.zsh itself asks in_scope,
# and tests/gw2/scope-check.zsh shows what each scope runs.

# Mach9's FEX smoke test (athei/mach9 smoke/fex.c), in FEX's default mode and with
# FEX_SMCCHECKS=full, as bin/bundle-wine.sh's run_fex runs it. Mach9 gives each
# run 90 seconds since v0.9.0, whose new cases need more than 20 on a hosted runner.
smoke='wine-build smoke test: x86_64 FEX cases passed'
check smoke-default both 160 fex.exe "$smoke"
check smoke-smcchecks-full both 160 fex.exe "$smoke" FEX_SMCCHECKS=full

# The same with FEX's log on and Wine's default channels. FEX says "FEX: Using hardware TSO"
# through __wine_dbg_output when the trap works (Source/Windows/Common/HardwareTSO.cpp), so
# hardware-tso says whether this runner has it.
check smoke-log both 160 fex.exe "$smoke" FEX_SILENTLOG=0 WINEDEBUG=
report hardware-tso smoke-log '*FEX: Using hardware TSO*'

# Which FEX ran: its version in the header of its stats object
version fex-version both 120 wait.exe 'gw2 test wait: passed'

# My FEX's counters (jdrly/gw2-on-mac#117), only under mine: the engine's FEX has no such fields,
# and on macOS it gives no slot to a thread after its first page's worth. counters.exe
# (tests/gw2/counters.c) starts 200 threads (read 1), exits into native code 101,000 times with
# 1,000 system calls among them (read 2), then outgrows the first code buffer and calls its code
# until the dynamic L1 has grown (read 3). Only its main thread does any of it, so its counts
# between two reads are that phase's, plus what the waits for the reader cost: a few dozen calls a
# second. With FEX_DYNAMICL1CACHE=0 the L1 never resizes.
counters='gw2 test counters: passed'
counted='thread <->: * code_buffer_moves=<1-> l1_resizes='

# counter <read> <thread id> <field>: the field's value in that thread's line of that read of the
# case, or -1 when there is none
counter() {
  local f=$prefix/$1 line=
  [[ -f $f ]] && line=${(M)${(f)"$(<$f)"}:#thread $2: *}
  if [[ $line == (#b)*\ $3=(<->)(|\ *) ]]; then print -- $match[1]; else print -- -1; fi
}

# delta <label> <from read> <to read> <thread id> <field>: how much the field grew between the two
# reads, or -1 when one has no such line
delta() {
  local a=$(counter "$1.reader.$2" "$4" "$5") b=$(counter "$1.reader.$3" "$4" "$5")
  if (( a < 0 || b < 0 )); then print -- -1; else print -- $(( b - a )); fi
}

# verdict <label> <ok or not> <what>
verdict() {
  if [[ $2 == ok ]]; then
    print "ok    $1: $3"
  else
    print "FAIL  $1: $3"
    failed+=1
  fi
}

# counters_check <label> <l1 resizes>: what the reads of that case have to show beyond its
# pattern, <l1 resizes> being a zsh pattern for the main thread's L1 resizes in phase 3
counters_check() {
  local label=$1 l1=$2 main tid r exits traps moves resizes log=()
  (( ${+ran[$label]} )) || return 0
  [[ -f $prefix/$label.log ]] && log=(${(f)"$(tr -d '\r' <"$prefix/$label.log")"})
  main=${${(M)log:#gw2 test counters: tid *}##* }
  local workers=(${=${(M)log:#gw2 test counters: workers *}#gw2 test counters: workers})
  integer missing=0
  # every one of the 200 has a slot
  for tid in $workers; do
    (( $(counter "$label.reader.1" "$tid" tso_switches) >= 0 )) || missing+=1
  done
  (( ${#workers} == 200 && missing == 0 )) && r=ok || r=no
  verdict $label-slots $r "${#workers} threads named, $missing of them without a slot"
  # phase 2 on the main thread: 101,000 exits; two switches for each Sleep(0) where FEX switches
  # hardware TSO per thread, none without it
  exits=$(delta $label 1 2 "$main" native_exits)
  traps=$(delta $label 1 2 "$main" tso_switches)
  (( exits >= 101000 && exits <= 106000 )) && r=ok || r=no
  verdict $label-exits $r "$exits exits into native code in phase 2, wanted 101,000 to 106,000"
  if [[ $(<$prefix/hardware-tso) == yes ]]; then
    (( traps >= 2000 && traps <= 2600 )) && r=ok || r=no
    verdict $label-tso $r "$traps hardware TSO switches in phase 2, wanted 2,000 to 2,600"
  else
    (( traps == 0 )) && r=ok || r=no
    verdict $label-tso $r "$traps hardware TSO switches in phase 2, wanted 0 without per-thread hardware TSO"
  fi
  # phase 3: at least one move to a new code buffer, and the L1 resizes
  moves=$(delta $label 2 3 "$main" code_buffer_moves)
  resizes=$(delta $label 2 3 "$main" l1_resizes)
  (( moves >= 1 )) && r=ok || r=no
  verdict $label-moves $r "$moves code buffer moves in phase 3, wanted 1 or more"
  [[ $resizes == $~l1 ]] && r=ok || r=no
  verdict $label-l1 $r "$resizes L1 resizes in phase 3, wanted $l1"
}

stats counters mine 300 counters.exe "$counters" "$counted<1->"
if [[ $which == mine ]]; then counters_check counters '<1->'; fi
stats counters-l1-fixed mine 300 counters.exe "$counters" "${counted}0" FEX_DYNAMICL1CACHE=0
if [[ $which == mine ]]; then counters_check counters-l1-fixed 0; fi

# The first code buffer's size, FEX_INITIALCODEBUFFERMB (jdrly/gw2-on-mac#112). codebuf.exe
# compiles more code than 16 MB holds and runs it twice, with a read of FEX's stats after each
# pass; codebuf_check.py judges the two reads. Unset, pass 2 compiles at least 20% of it again.
# At 128 one buffer holds both passes. An invalid value logs one error and acts as unset.
# FEX_SILENTLOG=0 shows that 128 logs no error and 100 logs one (__wine_dbg_output doesn't go
# through WINEDEBUG's channels). All of it runs under mine only: the engine's FEX doesn't know the
# variable, and the cases read the stats slots, which only my FEX's layout is sure to match.
codebuf() {
  local label=$1 mode=$2 engines=$3
  shift 3
  applies $engines || return 0
  stats $label $engines 600 codebuf.exe 'codebuf: passed' 'thread <->: *jit_count=<->*' "$@"
  (( ${+ran[$label]} )) || return 0
  python3 -I "$here/codebuf_check.py" $mode "$prefix/$label.log" "$prefix/$label.reader.1" "$prefix/$label.reader.2" ||
    failed+=1
}
codebuf codebuf-unset discard mine
codebuf codebuf-128 keep mine FEX_INITIALCODEBUFFERMB=128 FEX_SILENTLOG=0
codebuf codebuf-invalid invalid mine FEX_INITIALCODEBUFFERMB=100 FEX_SILENTLOG=0

# The stats object grows while threads count in their slots (jdrly/gw2-on-mac#139). slots.exe
# (tests/gw2/slots.c) keeps 8 threads counting in their slots while it starts 600 more, so the
# object grows five times under them. On macOS my FEX maps the whole object once and a growth maps
# nothing; before, each growth mapped it again over the live slots. One run: a pass can't prove
# the race gone, so more runs add cost, not proof. It has to pass, give every one of the 608
# threads a slot, and show native exits in each counting thread's. Under mine only, like the
# counters cases.
slots_check() {
  local label=$1 tid r log=()
  integer missing=0 quiet=0
  (( ${+ran[$label]} )) || return 0
  [[ -f $prefix/$label.log ]] && log=(${(f)"$(tr -d '\r' <"$prefix/$label.log")"})
  local counting=(${=${(M)log:#gw2 test slots: counting *}#gw2 test slots: counting})
  local waiting=(${=${(M)log:#gw2 test slots: waiting *}#gw2 test slots: waiting})
  for tid in $counting $waiting; do
    (( $(counter "$label.reader.1" "$tid" tso_switches) >= 0 )) || missing+=1
  done
  for tid in $counting; do
    (( $(counter "$label.reader.1" "$tid" native_exits) > 0 )) || quiet+=1
  done
  (( ${#counting} == 8 && ${#waiting} == 600 && missing == 0 && quiet == 0 )) && r=ok || r=no
  verdict $label-slots $r "${#counting} counting and ${#waiting} waiting threads named, $missing without a slot, $quiet counting threads with no exits counted"
}
stats slots mine 120 slots.exe 'gw2 test slots: passed' 'thread <->: *'
if [[ $which == mine ]]; then slots_check slots; fi

# Mach9's smoke test with the option at 16, in FEX's default mode, and at 128, with
# FEX_SMCCHECKS=full
check smoke-default-16 mine 160 fex.exe "$smoke" FEX_INITIALCODEBUFFERMB=16
check smoke-smcchecks-full-128 mine 160 fex.exe "$smoke" FEX_SMCCHECKS=full FEX_INITIALCODEBUFFERMB=128

# The watchdog's samples (jdrly/gw2-on-mac#132). hang.exe prints one line and sleeps for good, so
# run.zsh has to fail it at its 10-second limit and leave <label>.hang.<pid>.log for each Wine
# process of the run. It passes only when hang.exe got to its sleep and the sample of hang.exe itself
# (the case's program, or a command naming hang.exe) has frames: "(in <image>)" from sample,
# "frame #" from lldb. The lines under it name each sample and which tool gave it.
hang_check() {
  local out f head rc=0 files tools=() program=no slept=no
  integer stacks=0
  in_lane hang hang.exe && in_scope hang || return 0
  begin_case hang
  out=$("$here/run.zsh" "$wine" "$prefix" hang 10 'gw2 test hang: never' "$tests/hang.exe" 2>&1) || rc=$?
  [[ -f $prefix/hang.log ]] && tr -d '\r' <"$prefix/hang.log" | grep -xF 'gw2 test hang: sleeping' >/dev/null && slept=yes
  files=($prefix/hang.hang.<->.log(Nn))
  for f in $files; do
    head=$(head -n 1 "$f")
    tools+=(${${(M)${(f)"$(<$f)"}:#tool: *}#tool: })
    print -r -- "      ${f:t}: $head"
    if grep -qE '\(in [^)]+\)|frame #[0-9]' "$f"; then
      stacks+=1
      [[ $head == *"(the case's program)"* || ${(L)head} == *hang.exe* ]] && program=yes
    fi
  done
  if (( rc == 1 )) && [[ $slept == yes && $program == yes && $out == *'(exit 137, the time limit)'* && $out == *'where it stood: '* ]]; then
    print "ok    hang: hang.exe's own sample has a stack; ${#files} samples, $stacks with frames, from ${(j:; :)${(@u)tools}}"
  else
    print "FAIL  hang: exit $rc, slept $slept, hang.exe's sample with frames $program, ${#files} samples, $stacks with frames"
    print -r -- "$out" | sed 's/^/      /'
    failed+=1
  fi
}
if [[ $which == mine ]]; then hang_check; fi

# jdrly/gw2-on-mac#113: FEX_HARDWARETSOSYSCALLS, switch (the default) and keep. The engine's FEX
# doesn't know the option, and its stats slots have no trap count, so these run under mine only.
# tso-keep says whether keep took effect: FEX logs it only when threads are switched one by one,
# so it has to agree with hardware-tso.
check smoke-tso-switch mine 160 fex.exe "$smoke" FEX_HARDWARETSOSYSCALLS=switch
check smoke-tso-keep mine 160 fex.exe "$smoke" FEX_HARDWARETSOSYSCALLS=keep
# On Depot's M4 0 to 3 of the child's protects land inside a compile with keep, and with none the
# program fails, having checked nothing: 8 of 20 runs (jdrly/gw2-on-mac#673)
GW2_TEST_AGAIN='wine-build smoke test: x86_64 cross_process_protect failed, line 2455: no protect of the child ran inside a call' \
  check smoke-tso-keep-smcchecks-full mine 160 fex.exe "$smoke" FEX_HARDWARETSOSYSCALLS=keep FEX_SMCCHECKS=full
check smoke-tso-keep-log mine 160 fex.exe "$smoke" FEX_HARDWARETSOSYSCALLS=keep FEX_SILENTLOG=0 WINEDEBUG=
if [[ $which == mine ]]; then report tso-keep smoke-tso-keep-log '*FEX: Keeping hardware TSO across syscalls*'; fi

# Four threads in a ring of fence-free queues for 10 seconds, a syscall on every pass. keep moved
# 150 million items in that time (905 million in 60 s in run 43331549134), switch 3.6 million.
check tsoqueue-switch mine 150 tsoqueue.exe 'gw2 test tsoqueue: passed' FEX_HARDWARETSOSYSCALLS=switch
check tsoqueue-keep mine 150 tsoqueue.exe 'gw2 test tsoqueue: passed' FEX_HARDWARETSOSYSCALLS=keep

# tsocalls_traps <label> <mode>: the trap count of each of tsocalls.exe's loop threads, per
# iteration, from <label>.log's thread ids and the last read of <label>.reader.<n>. With hardware
# TSO: under switch about two per iteration of close and qpc (1.9 to 2.1), under keep fewer than
# one per 1,000; the native loop fewer than one per 1,000 in both. Without it every count is 0.
# tso_field is fexstats's name for the count (#117), one per trap. 100,000 iterations a loop: the
# close loop costs 40 to 70 us an iteration, so a million took 40 s and 70 s in run 43331549134,
# and a tenth still tells two traps an iteration from fewer than 100 in all.
tso_field=tso_switches tsocalls_iterations=100000
tsocalls_traps() {
  [[ $which == mine ]] || return 0
  local label=$1 mode=$2 hw=no keep=no loop line tid traps want ok=1 said=()
  (( ${+ran[$label]} )) || return 0
  [[ -f $prefix/hardware-tso ]] && hw=$(<$prefix/hardware-tso)
  [[ -f $prefix/tso-keep ]] && keep=$(<$prefix/tso-keep)
  local reads=($prefix/$label.reader.<->(Nn))
  local log=(${(f)"$(tr -d '\r' <"$prefix/$label.log")"})
  local last=(${(f)"$( (( ${#reads} )) && cat "$reads[-1]")"})
  if [[ $keep != "$hw" ]]; then
    print "FAIL  $label-traps: keep took effect: $keep, hardware TSO: $hw"
    failed+=1
    return 0
  fi
  integer n=$tsocalls_iterations
  for loop in native close qpc; do
    line=${log[(r)gw2 test tsocalls: $loop thread *]}
    tid=${${line#*thread }%% *}
    line=${last[(r)thread $tid: *]}
    traps=
    [[ $line == *" $tso_field="<->(|" "*) ]] && traps=${${line#* $tso_field=}%% *}
    if [[ -z $tid || -z $traps ]]; then
      print "FAIL  $label-traps: no $tso_field for the $loop loop's thread ${tid:-?}"
      failed+=1
      return 0
    fi
    said+=("$loop $traps")
    if [[ $hw != yes ]]; then
      (( traps == 0 )) || ok=0
    elif [[ $mode == switch && $loop != native ]]; then
      (( 10 * traps >= 19 * n && 10 * traps <= 21 * n )) || ok=0
    else
      (( 1000 * traps < n )) || ok=0
    fi
  done
  if (( ok )); then
    print "ok    $label-traps: $n iterations, hardware TSO $hw, traps: ${(j:, :)said}"
  else
    print "FAIL  $label-traps: $n iterations, hardware TSO $hw, traps: ${(j:, :)said}"
    failed+=1
  fi
}
stats tsocalls-switch mine 300 tsocalls.exe 'gw2 test tsocalls: passed' 'thread <->: *' \
  FEX_HARDWARETSOSYSCALLS=switch GW2_TSOCALLS_ITERATIONS=$tsocalls_iterations
tsocalls_traps tsocalls-switch switch
stats tsocalls-keep mine 300 tsocalls.exe 'gw2 test tsocalls: passed' 'thread <->: *' \
  FEX_HARDWARETSOSYSCALLS=keep GW2_TSOCALLS_ITERATIONS=$tsocalls_iterations
tsocalls_traps tsocalls-keep keep

# jdrly/gw2-on-mac#161: FEX_DISPATCHERL1LOOKUP, the dispatcher's own look in L1. l1lookup.exe
# (tests/gw2/l1lookup.c) has qsort in ucrtbase.dll call a comparator in the program at least
# 100,000 times between its two reads, each call an entry from native code and its return an exit
# into native code. Off, each entry is a lookup in C++ that L1 answers, so l1_hits grows by about
# the calls (99% to 110%: a shrink of the dynamic L1 sends a few to L3). On, the dispatcher answers
# them, and l1_hits grows by fewer than 100. On is the default since jdrly/gw2-on-mac#266, so the
# on case runs with the variable unset. native_exits has to grow by at least the calls in both
# modes, or qsort didn't run as native code and the case proves nothing. Under mine only: the engine's
# FEX doesn't know the switch, and l1_hits is padding in its slots.
l1lookup_check() {
  local label=$1 mode=$2 main calls hits exits r log=()
  (( ${+ran[$label]} )) || return 0
  [[ -f $prefix/$label.log ]] && log=(${(f)"$(tr -d '\r' <"$prefix/$label.log")"})
  main=${${(M)log:#gw2 test l1lookup: tid *}##* }
  calls=${${(M)log:#gw2 test l1lookup: calls *}##* }
  [[ $calls == <-> ]] || calls=0
  hits=$(delta $label 1 2 "$main" l1_hits)
  exits=$(delta $label 1 2 "$main" native_exits)
  (( calls >= 100000 && exits >= calls )) && r=ok || r=no
  verdict $label-native $r "$calls comparator calls, $exits exits into native code, wanted at least 100,000 and at least the calls"
  if [[ $mode == off ]]; then
    (( hits >= 0 && 100 * hits >= 99 * calls && 10 * hits <= 11 * calls )) && r=ok || r=no
    verdict $label-hits $r "$hits L1 hits in C++ for $calls calls, wanted 99% to 110% of them"
  else
    (( hits >= 0 && hits < 100 )) && r=ok || r=no
    verdict $label-hits $r "$hits L1 hits in C++ for $calls calls, wanted fewer than 100"
  fi
}
stats l1lookup-off mine 120 l1lookup.exe 'gw2 test l1lookup: passed' 'thread <->: * l1_hits=<->*' FEX_DISPATCHERL1LOOKUP=0
if [[ $which == mine ]]; then l1lookup_check l1lookup-off off; fi
stats l1lookup-on mine 120 l1lookup.exe 'gw2 test l1lookup: passed' 'thread <->: * l1_hits=<->*'
if [[ $which == mine ]]; then l1lookup_check l1lookup-on on; fi

# Single steps and int3 into code already in L1 (tests/gw2/singlestep.c): each resume goes through
# the dispatcher, whose trap flag check has to come before its L1 lookup. Under both FEXes with
# the switch unset, which under mine is on, and under mine with it off. Mach9's smoke test, with
# and without FEX_SMCCHECKS=full, whose invalidations clear L1 entries that the dispatcher reads,
# runs above with the switch on, and here with it off. These three keep the host PC lookup on,
# which the engine-like set at the end of this file turns off too.
check singlestep both 60 singlestep.exe 'gw2 test singlestep: passed'
check singlestep-l1lookup-off mine 60 singlestep.exe 'gw2 test singlestep: passed' FEX_DISPATCHERL1LOOKUP=0
check smoke-l1lookup-off mine 160 fex.exe "$smoke" FEX_DISPATCHERL1LOOKUP=0
check smoke-l1lookup-off-smcchecks-full mine 160 fex.exe "$smoke" FEX_DISPATCHERL1LOOKUP=0 FEX_SMCCHECKS=full

# A crash shows as one (jdrly/gw2-on-mac#132). crash.exe prints one line and writes to address 16.
# With the prefix's crash dialog off (run.zsh), winedbg --auto prints the exception and the
# backtrace into the log and the program ends with an exit of its own, within seconds. With the
# dialog on, winedbg would sit in it until the 60-second limit (exit 137), and the log would have
# no backtrace. Under both FEXes: each prefix gets the setting when run.zsh boots it.
# crash_check [<label> <VAR=value>...]: the case under that label, crash by default, with those
# variables
crash_check() {
  local label=${1:-crash} out rc=0 crashed=no backtrace=no
  (( $# )) && shift
  in_lane $label crash.exe && in_scope $label "$@" || return 0
  begin_case $label
  integer start=$SECONDS took
  out=$("$here/run.zsh" "$wine" "$prefix" $label 60 'gw2 test crash: never' "$tests/crash.exe" "$@" 2>&1) || rc=$?
  took=$(( SECONDS - start ))
  local log=()
  [[ -f $prefix/$label.log ]] && log=(${(f)"$(tr -d '\r' <"$prefix/$label.log")"})
  (( ${log[(I)gw2 test crash: crashing]} )) && crashed=yes
  (( ${log[(I)Backtrace:]} )) && backtrace=yes
  if (( rc == 1 )) && [[ $crashed == yes && $backtrace == yes && $out == *', a crash: wine: Unhandled page fault '* &&
    $out != *'(exit 137'* && $out != *'processes left behind'* ]]; then
    # outside quotes, where (f) gives lines and (M) keeps the one
    local line=(${(M)${(f)out}:#FAIL  $label *})
    print -r -- "ok    $label: ${line[1]#FAIL  $label }, with winedbg's backtrace in $label.log"
  else
    print "FAIL  $label: exit $rc after $took s, got to the crash $crashed, backtrace $backtrace"
    print -r -- "$out" | sed 's/^/      /'
    failed+=1
  fi
}
crash_check

# jdrly/gw2-on-mac#162: FEX_ENTRYHEADERLOOKUP, under which no block entry stores its header and
# FEX finds the block of a fault, suspend or SMC write from the host PC. It is on by default since
# jdrly/gw2-on-mac#266, so every case above that sets nothing runs with it. entryfault.exe
# (tests/gw2/entryfault.c) faults at a function's first block, after a call returns, three calls
# deep and in a hot loop, writes into the block it runs in, and suspends a thread spinning in
# translated code 1,000 times. Under both FEXes with the option unset: the engine's FEX, which
# checks the program, and mine with it on. With it off, entryfault runs in the engine-like set at
# the end of this file.
lookupsoff=(FEX_ENTRYHEADERLOOKUP=0 FEX_DISPATCHERL1LOOKUP=0)
entryfault='gw2 test entryfault: passed'
check entryfault both 120 entryfault.exe "$entryfault"

# jdrly/gw2-on-mac#118: FEX_HOSTFEATURES=disableavx hides AVX from an ARM64EC process. avx.exe
# (tests/gw2/avx.c) asks every way a program can (CPUID, XGETBV, IsProcessorFeaturePresent,
# SystemCpuInformation, the shared data page, GetEnabledXStateFeatures) and runs a small kernel on
# its SSE2 path and, where it sees AVX2, on its AVX2 path. GW2_AVX_EXPECT says which answers it
# wants. Without the option AVX is seen under both FEXes; the engine's FEX ignores the option, so
# hidden runs under mine only. Under mine both have the two lookups on, their default. Then Mach9's
# smoke test with the option, in both modes and with the lookups off.
avx='gw2 test avx: passed'
noavx=FEX_HOSTFEATURES=disableavx
check avx-seen both 60 avx.exe "$avx" GW2_AVX_EXPECT=seen
check_avx_hidden() {
  local label=$1 wine=${GW2_APFLG_WINE:-$wine} prefix=$work/mine-noavx
  local -x WINE_HEAT_NO_AVX=1
  shift
  check "$label" mine 60 avx.exe "$avx" GW2_AVX_EXPECT=hidden "$@"
}
check_avx_hidden avx-hidden $noavx
check_avx_hidden avx-hidden-apflg GW2_EXPECT_AES=1 FEX_HOSTFEATURES=disableavx,enableapflg,enablecrypto
check smoke-noavx mine 160 fex.exe "$smoke" $noavx
check smoke-noavx-smcchecks-full mine 160 fex.exe "$smoke" $noavx FEX_SMCCHECKS=full
check smoke-noavx-lookups-off mine 160 fex.exe "$smoke" $noavx $lookupsoff

# jdrly/gw2-on-mac#343: FEX_RETURNLOOKUPOUTOFLINE, under which a return the call-return stack
# predicts falls through to its ret and the L1 lookup for the others sits after the unit's code.
# retlookup.exe (tests/gw2/retlookup.c) returns with the prediction holding, to swapped and pushed
# return addresses, through the dispatcher and through L1, and under single steps, where every
# return is in a block that checks TF and misses the prediction. Off, under both FEXes, and on.
# Only the results count: a return through L1 can land in a block compiled without TF checks and
# lose the step there, under both FEXes (jdrly/gw2-on-mac#168).
retlookup='gw2 test retlookup: passed'
retout=FEX_RETURNLOOKUPOUTOFLINE=1
check retlookup both 60 retlookup.exe "$retlookup"
check retlookup-on mine 60 retlookup.exe "$retlookup" $retout

# jdrly/gw2-on-mac#391: FEX_GUESTADDRESSLITERALS, under which a guest address above 4 GB is one
# ldr of a literal after the unit's code, and an instruction that reads and writes [rip + ...]
# builds the address once. ripaddr.exe (tests/gw2/ripaddr.c), whose image sits at 0x140000000 as
# GW2's does, runs 26 instructions that write memory on [rip + ...] and through a register, which
# have to agree, and calls directly and through [rip + ...]. Off, under both FEXes, and on.
ripaddr='gw2 test ripaddr: passed'
addrlit=FEX_GUESTADDRESSLITERALS=1
check ripaddr both 60 ripaddr.exe "$ripaddr"
check ripaddr-on mine 60 ripaddr.exe "$ripaddr" $addrlit

# jdrly/gw2-on-mac#392: FEX_EXITFPCRCHECK. Under afp without AFP, an exit from JIT code into native
# code skips its FPCR read, and FEX logs "Exits to native code skip the FPCR check". fpcr.exe
# (tests/gw2/fpcr.c) calls a native function in fpcr.dll 1,000 times and fails if one found
# FPCR.AH or FPCR.NEP set. With FEX_HOSTFEATURES=enableafp the JIT sets both at each entry, so the
# exit has to clear them: under both FEXes with the variable unset (always), and under mine with
# afp, which has to keep the full exit while AFP is in use. afp-cpu says whether this runner's CPU
# keeps AH at all. Where it doesn't, those two cases pass whatever the exit does, and only
# exit_thunk's checks of the log line say which exit FEX chose. Then afp alone, and Mach9's smoke
# test with it.
fpcr='gw2 test fpcr: passed'
fpcrlog=(FEX_SILENTLOG=0 WINEDEBUG=)
# exit_thunk <label> <yes|no> [<line>]: whether FEX logged "FEX: <line>", by default that it chose the
# exits without the FPCR check
exit_thunk() {
  [[ $which == mine ]] && (( ${+ran[$1]} )) || return 0
  local line=${3:-Exits to native code skip the FPCR check} said=no log=()
  [[ -f $prefix/$1.log ]] && log=(${(f)"$(tr -d '\r' <"$prefix/$1.log")"})
  (( ${log[(I)*FEX: $line*]} )) && said=yes
  if [[ $said == "$2" ]]; then
    print "ok    $1-exit: $line: $said"
  else
    print "FAIL  $1-exit: $line: $said, wanted $2"
    failed+=1
  fi
}
check fpcr-enableafp both 40 fpcr.exe "$fpcr" FEX_HOSTFEATURES=enableafp $fpcrlog
report afp-cpu fpcr-enableafp '*this CPU keeps FPCR.AH: yes*'
exit_thunk fpcr-enableafp no
check fpcr-afp-enableafp mine 40 fpcr.exe "$fpcr" FEX_EXITFPCRCHECK=afp FEX_HOSTFEATURES=enableafp $fpcrlog
exit_thunk fpcr-afp-enableafp no
check fpcr-afp mine 40 fpcr.exe "$fpcr" FEX_EXITFPCRCHECK=afp $fpcrlog
exit_thunk fpcr-afp yes
check smoke-exitfpcr-afp mine 160 fex.exe "$smoke" FEX_EXITFPCRCHECK=afp

# jdrly/gw2-on-mac#395: FEX_FOLDBRANCHPASTMARKERS, under which a compare with zero and the jz or jnz
# after it fold into one cbz or cbnz, and a float compare's axflag into the branch, when the flags
# are dead after the jump. foldbranch.exe (tests/gw2/foldbranch.c) compares, branches and loads on
# both exits, on inputs that take each exit, and faults at those loads: the exception has to name
# the load of the exit x86 takes. The flags at the fault are printed, not checked: the fold drops
# the compare or the axflag (ADR 0015). Off, under both FEXes, on, and on with
# FEX_EXTENDEDDEBUGINFO=1, which gives every instruction a RIP entry, so a folded compare's entry
# and its jump's share a host address.
foldbranch='gw2 test foldbranch: passed'
foldout=FEX_FOLDBRANCHPASTMARKERS=1
check foldbranch both 60 foldbranch.exe "$foldbranch"
check foldbranch-on mine 60 foldbranch.exe "$foldbranch" $foldout
check foldbranch-on-extendeddebuginfo mine 60 foldbranch.exe "$foldbranch" $foldout FEX_EXTENDEDDEBUGINFO=1

# jdrly/gw2-on-mac#389: FEX_SKIPRETURNSITESUSPENDCHECK, under which the block a call returns to
# doesn't poll the suspend doorbell. callloop.exe (tests/gw2/callloop.c) suspends a thread 1,000
# times in a loop that makes a direct call and in one that makes an indirect call, each closed by a
# je back. Off, under both FEXes, the suspends land at the leaf's entry and after the call. On,
# every one lands at the leaf's entry, the only poll left in an iteration.
callloop='gw2 test callloop: passed'
skipret=FEX_SKIPRETURNSITESUSPENDCHECK=1
check callloop both 60 callloop.exe "$callloop" GW2_CALLLOOP_EXPECT=both
check callloop-on mine 60 callloop.exe "$callloop" GW2_CALLLOOP_EXPECT=leaf $skipret

# jdrly/gw2-on-mac#390: FEX_ABIFLAGS, under which the arithmetic flags are dead at a call and a
# return in the main executable's .text, as the Windows x64 ABI leaves them undefined there.
# abiflags.exe (tests/gw2/abiflags.c) passes CF and ZF across returns and calls from routines in a
# section of their own, outside .text, where every flag has to arrive. Off, under both FEXes, and at
# both, where FEX also logs the range it registered: abi_range checks that it is the .text the
# program prints.
abiflags='gw2 test abiflags: passed'
abiout=FEX_ABIFLAGS=both
# abi_range <label>: FEX's logged range is the program's .text
abi_range() {
  [[ $which == mine ]] && (( ${+ran[$1]} )) || return 0
  local log=() text fex
  [[ -f $prefix/$1.log ]] && log=(${(f)"$(tr -d '\r' <"$prefix/$1.log")"})
  text=${${log[(r)gw2 test abiflags: .text *]:-}##* }
  fex=${${log[(r)*FEX: ABIFlags * in the main executable?s .text *]:-}##* }
  if [[ -n $text && $text == "$fex" ]]; then
    print "ok    $1-range: FEX's range is the program's .text, $text"
  else
    print "FAIL  $1-range: FEX logged '${fex:-nothing}', the program's .text is '${text:-unknown}'"
    failed+=1
  fi
}
check abiflags both 60 abiflags.exe "$abiflags"
check abiflags-both mine 60 abiflags.exe "$abiflags" $abiout FEX_SILENTLOG=0 WINEDEBUG=
abi_range abiflags-both

# jdrly/gw2-on-mac#407: FEX_EXITDOORBELLFROMFRAME. An exit from JIT code into native code reads the
# suspend doorbell from the frame in x28, and FEX logs "Exits to native code read the suspend
# doorbell from the frame". exitbell.exe (tests/gw2/exitbell.c) has a native function return to its
# native caller through check_target_ec 1,000 times, then suspends a thread that loops over calls to
# native code 1,000 times, and each suspend has to come within 10 s. Off under both FEXes, then on
# with the full exit, and on with FEX_PROFILESTATS, whose threads take the counted exit. With
# FEX_SKIPRETURNSITESUSPENDCHECK=1 the exit's check is the only poll in the loop: the block the call
# returns to doesn't poll, and the loop closes with a je back, which doesn't either. A doorbell rung
# while the thread runs JIT code is then answered there or not at all, so an exit that missed it
# fails the suspend's 10 s, on and off. The dev set below has both switches and afp, and
# counters-dev the counted exit with afp. The program prints how many suspends stopped in FEX's DLL,
# and exitbell-in-fex says whether any did: a suspend the exit's doorbell check takes resumes there.
# Then Mach9's smoke test with it.
exitbell='gw2 test exitbell: passed'
bell=FEX_EXITDOORBELLFROMFRAME=1
belllog='Exits to native code read the suspend doorbell from the frame'
check exitbell both 90 exitbell.exe "$exitbell" $fpcrlog
exit_thunk exitbell no "$belllog"
check exitbell-on mine 90 exitbell.exe "$exitbell" $bell $fpcrlog
exit_thunk exitbell-on yes "$belllog"
if [[ $which == mine ]]; then report exitbell-in-fex exitbell-on "*suspends in FEX's DLL: [1-9]*"; fi
check exitbell-on-profilestats mine 90 exitbell.exe "$exitbell" $bell FEX_PROFILESTATS=1
check exitbell-skipret mine 90 exitbell.exe "$exitbell" $skipret
check exitbell-on-skipret mine 90 exitbell.exe "$exitbell" $bell $skipret
check smoke-exitbell mine 160 fex.exe "$smoke" $bell
# jdrly/gw2-on-mac#408, #456: FEX_INLINECALLS, under which a direct call to a callee of at most that
# many instructions that leaves only by its ret or by calls compiles into the caller's unit;
# FEX_INLINECALLSITES, a file of the call sites that may; and FEX_INLINERETELIDE, under which on
# ARM64EC a single-site inlined read-only leaf keeps its call-site push and skips the return-address
# pop, compare and miss exit. inlinecall.exe (tests/gw2/inlinecall.c) suspends 1,000 times each
# three loops (two memory-writing leaves above and below their caller, plus a pure leaf), takes
# 1,000 access violations each in two VEH-caught/resumed callees and 1,000 in a Windows x64 SEH
# unwound callee, and checks pure/read-only/ret $8 leaves plus direct [rsp] and pointer-aliased
# [rsp] overwrites. Off under both FEXes, on at 8, with FEX_INLINERETELIDE=1 (and with
# FEX_SMCCHECKS=full), with a list of ten of the eleven sites, and with an unreadable list.
inlinecall='gw2 test inlinecall: passed'
inlineon=FEX_INLINECALLS=8
inlinelog=(FEX_DISASSEMBLE=stats FEX_SILENTLOG=0 WINEDEBUG=)
# inline_sites <label> <name>...: FEX's log names the program's call sites given as inlined, and none
# of its others
inline_sites() {
  local label=$1
  shift
  [[ $which == mine ]] && (( ${+ran[$label]} )) || return 0
  local log=() site wrong=() inlined
  [[ -f $prefix/$label.log ]] && log=(${(f)"$(tr -d '\r' <"$prefix/$label.log")"})
  local sites=(${${(M)log:#gw2 test inlinecall: site *}#gw2 test inlinecall: site })
  for site in $sites; do
    inlined=0
    (( ${log[(I)*Inlined call: return ${${=site}[2]} *]} )) && inlined=1
    (( inlined == ${@[(Ie)${${=site}[1]}]} > 0 )) || wrong+=(${${=site}[1]})
  done
  if (( ${#sites} == 11 && ! ${#wrong} )); then
    print "ok    $label-sites: FEX inlined $* and no other of the program's 11 calls"
  else
    print "FAIL  $label-sites: the program named ${#sites} calls, wanted $* inlined, wrong: ${wrong:-all}"
    failed+=1
  fi
}
# inline_elided <label> <elided-list>: checks each site's ret-elided tag in FEX's log
# (jdrly/gw2-on-mac#456). Every site in <elided-list> has ret-elided, and every other site does not.
inline_elided() {
  local label=$1 elided=(${=2})
  [[ $which == mine ]] && (( ${+ran[$label]} )) || return 0
  local log=() site wrong=() name addr got want
  [[ -f $prefix/$label.log ]] && log=(${(f)"$(tr -d '\r' <"$prefix/$label.log")"})
  local sites=(${${(M)log:#gw2 test inlinecall: site *}#gw2 test inlinecall: site })
  for site in $sites; do
    name=${${=site}[1]}
    addr=${${=site}[2]}
    got=0
    (( ${log[(I)*Inlined call: return $addr * ret-elided]} )) && got=1
    want=0
    (( ${elided[(Ie)$name]} )) && want=1
    (( got == want )) || wrong+=("$name:$got!=$want")
  done
  if (( ${#sites} == 11 && ! ${#wrong} )); then
    print "ok    $label-elide: ret-elided (${2:-none}), none on the rest"
  else
    print "FAIL  $label-elide: wrong elision tags: ${wrong:-none (${#sites} sites)}"
    failed+=1
  fi
}
# inline_said <label> <pattern>: FEX's log has a line that matches
inline_said() {
  [[ $which == mine ]] && (( ${+ran[$1]} )) || return 0
  local log=()
  [[ -f $prefix/$1.log ]] && log=(${(f)"$(tr -d '\r' <"$prefix/$1.log")"})
  if (( ${log[(I)$~2]} )); then
    print "ok    $1-log: FEX said $2"
  else
    print "FAIL  $1-log: no line of FEX's log matches $2"
    failed+=1
  fi
}
inlineallsites=(loop-above loop-below loop-pure catch-above catch-below seh-catch pure ro ret8 write-rsp write-ptr)
inlineelidesites="loop-pure catch-above catch-below seh-catch pure ro ret8"
check inlinecall both 60 inlinecall.exe "$inlinecall" GW2_INLINECALL_EXPECT=off
check inlinecall-on mine 60 inlinecall.exe "$inlinecall" GW2_INLINECALL_EXPECT=inlined $inlineon $inlinelog
inline_sites inlinecall-on $inlineallsites
inline_elided inlinecall-on ""
# jdrly/gw2-on-mac#456: FEX_INLINERETELIDE=1 elides safe single-site read-only leaves while keeping
# their call-site push, and leaves memory-writing / [rsp]-modifying callees alone.
retelide=FEX_INLINERETELIDE=1
fallthrough=($inlineon $retelide FEX_INLINECALLS_FALLTHROUGH=1)
check inlinecall-fallthrough mine 60 inlinecall.exe "$inlinecall" GW2_INLINECALL_EXPECT=inlined $fallthrough $inlinelog
inline_sites inlinecall-fallthrough $inlineallsites
inline_elided inlinecall-fallthrough "$inlineelidesites"
check singlestep-fallthrough mine 60 singlestep.exe 'gw2 test singlestep: passed' $fallthrough
check inlinecall-retelide mine 60 inlinecall.exe "$inlinecall" GW2_INLINECALL_EXPECT=inlined $inlineon $retelide $inlinelog
inline_sites inlinecall-retelide $inlineallsites
inline_elided inlinecall-retelide "$inlineelidesites"
check inlinecall-retelide-smcchecks-full mine 160 inlinecall.exe "$inlinecall" GW2_INLINECALL_EXPECT=inlined $inlineon $retelide FEX_SMCCHECKS=full $inlinelog
inline_sites inlinecall-retelide-smcchecks-full $inlineallsites
inline_elided inlinecall-retelide-smcchecks-full "$inlineelidesites"
if [[ $which == mine ]] && (( ${+ran[inlinecall]} )); then
  # the offsets from the image base the off case printed, one a line, all but catch-below's, and the
  # list's path as Wine sees it (Z:\ is the Mac's root)
  sitelog=(${(f)"$(tr -d '\r' <"$prefix/inlinecall.log" 2>/dev/null)"})
  sitelog=(${(M)sitelog:#gw2 test inlinecall: site *})
  print -l -- ${${sitelog:#* catch-below *}##* } >"$prefix/inlinecall-sites.txt"
  sitelist="Z:${prefix//\//\\}\\inlinecall-sites.txt"
  check inlinecall-list mine 60 inlinecall.exe "$inlinecall" GW2_INLINECALL_EXPECT=inlined $inlineon FEX_INLINECALLSITES=$sitelist $inlinelog
  inline_sites inlinecall-list loop-above loop-below loop-pure catch-above seh-catch pure ro ret8 write-rsp write-ptr
  inline_said inlinecall-list '*FEX: InlineCalls 8 at 10 call sites from *'
  check inlinecall-small mine 60 inlinecall.exe "$inlinecall" GW2_INLINECALL_EXPECT=any $fallthrough \
    FEX_INLINECALLSITES=$sitelist FEX_INLINECALLS_SMALL=2 FEX_SUSPENDWITHOUTPOLL=1 $inlinelog
  inline_said inlinecall-small '*FEX: InlineCalls 8 at 10 call sites from *'
  inline_sites inlinecall-small $inlineallsites
  inline_elided inlinecall-small "$inlineelidesites"
fi
check inlinecall-unreadable mine 60 inlinecall.exe "$inlinecall" GW2_INLINECALL_EXPECT=off $inlineon \
  'FEX_INLINECALLSITES=Z:\nonexistent\inlinecall-sites.txt' FEX_SILENTLOG=0 WINEDEBUG=
inline_said inlinecall-unreadable "*FEX: InlineCalls: can't read *, nothing inlines*"

# jdrly/gw2-on-mac#393: FEX_MEMCPYTAIL, under which a non-overlapping rep movsb copies the 1 to 31
# bytes left after its 32-byte loop with a 16/8/4/2/1 ladder in both directions while overlapping
# copies (|dst - src| < 32) keep the byte-by-byte loop. memcpytail.exe tests every distance in
# -64..+64 and every count in 0..130 in both directions, disjoint copies across all 16x16
# alignments, guard bytes, final rdi/rsi/rcx, arithmetic flags and DF, MSVC's ERMS stub shape,
# rep movsw/d/q and rep stosb. Off under both FEXes, on under mine, and in the rerun sets.
memcpytail='gw2 test memcpytail: passed'
memcpytailon=FEX_MEMCPYTAIL=1
check memcpytail both 60 memcpytail.exe "$memcpytail"
check memcpytail-on mine 60 memcpytail.exe "$memcpytail" $memcpytailon

# jdrly/gw2-on-mac#454: FEX_BITTESTFOLD, under which single-bit test + jz/jnz (8/16/32/64-bit) and
# constant-bit bt/btc + jc/jnc fold into one tbz or tbnz when flags are dead after the jump.
# bittestfold.exe (tests/gw2/bittestfold.c) runs those cases, late register overwrites, negative
# cases and live-flag checks, and faults at the first load of both exits. Off under both FEXes, on,
# and on with FEX_EXTENDEDDEBUGINFO=1.
bittestfold='gw2 test bittestfold: passed'
bittestout=FEX_BITTESTFOLD=1
check bittestfold both 60 bittestfold.exe "$bittestfold"
check bittestfold-on mine 60 bittestfold.exe "$bittestfold" $bittestout
check bittestfold-on-extendeddebuginfo mine 60 bittestfold.exe "$bittestfold" $bittestout FEX_EXTENDEDDEBUGINFO=1

# jdrly/gw2-on-mac#455: FEX_COPYPROP, under which intra-block register-to-register copies propagate,
# dead copy stores drop before a full-width overwrite, and one-source VZip(VDup, VDup) shufps
# broadcasts collapse into a single dup. copyprop.exe (tests/gw2/copyprop.c) checks shufps
# broadcasts (0x00/0x55/0xAA/0xFF), non-broadcast and source-modified shufps, scalar mulss after
# movaps, GPR copy chains, xchg swaps, partial-width writes, and faulting loads that must preserve
# both the copied register at the fault and a handler's mutation after resume.
copyprop='gw2 test copyprop: passed'
copypropon=FEX_COPYPROP=1
check copyprop both 60 copyprop.exe "$copyprop"
check copyprop-on mine 60 copyprop.exe "$copyprop" $copypropon
check copyprop-on-extendeddebuginfo mine 60 copyprop.exe "$copyprop" $copypropon FEX_EXTENDEDDEBUGINFO=1

# jdrly/gw2-on-mac#394: FEX_INDIRECTCALLCACHE, under which an indirect call or non-indexed memory
# indirect jump arms once on its first x86 target into a guarded direct call or jump, while ARM64EC
# targets route straight to the L1 lookup. indirectcache.exe (tests/gw2/indirectcache.c) tests
# monomorphic and polymorphic indirect calls and jumps, flag preservation, native ARM64EC targets
# (first-seen native and mixed with x86), single-stepping unarmed and armed sites, two threads
# calling through one shared site with different targets while a third invalidates the first target
# (100,000 rounds), and concurrent arming races on fresh unarmed sites. Off under both FEXes, on
# under mine, and in the rerun sets.
indirectcache='gw2 test indirectcache: passed'
icacheon=FEX_INDIRECTCALLCACHE=1
check indirectcache both 120 indirectcache.exe "$indirectcache"
check indirectcache-on mine 120 indirectcache.exe "$indirectcache" $icacheon

# FEX_FOLDCFGDISPATCH, under which a call or a tail jump through the image's Control Flow Guard
# dispatch slot goes straight to rax while the slot holds the image's `jmp rax`. cfgdispatch.exe
# (tests/gw2/cfgdispatch.c) tests x86 and native ARM64EC targets, a target that faults, single-step,
# and another slot value and other thunk code between two calls. Off under both FEXes, on under mine,
# alone and with the indirect call cache, which then arms each site on its own target, and with
# FEX_TRUSTREADONLYDATA, under which a site doesn't load the slot until a protect of its page.
cfgdispatch='gw2 test cfgdispatch: passed'
cfgfoldon=FEX_FOLDCFGDISPATCH=1
check cfgdispatch both 60 cfgdispatch.exe "$cfgdispatch"
check cfgdispatch-on mine 60 cfgdispatch.exe "$cfgdispatch" $cfgfoldon
check cfgdispatch-on-indirectcache mine 60 cfgdispatch.exe "$cfgdispatch" $cfgfoldon $icacheon
check cfgdispatch-trust mine 60 cfgdispatch.exe "$cfgdispatch" $cfgfoldon FEX_TRUSTREADONLYDATA=1
check cfgdispatch-trust-indirectcache mine 60 cfgdispatch.exe "$cfgdispatch" $cfgfoldon $icacheon FEX_TRUSTREADONLYDATA=1

# FEX_NATIVELEAFCALLS, under which a call to a short function of the engine's DLLs runs FEX's own body of
# it. nativeleaf.exe (tests/gw2/nativeleaf.c) tests results, a refused call, a fault, a contested lock,
# a suspended thread and another slot value. The fault's Rip says whether a body ran, which
# GW2_NATIVELEAF_EXPECT=on asks for. Off under both FEXes, on under mine, alone and with
# FEX_SUSPENDWITHOUTPOLL, whose suspends move the call out of line.
nativeleaf='gw2 test nativeleaf: passed'
leafon=(FEX_NATIVELEAFCALLS=1 FEX_TRUSTREADONLYDATA=1 FEX_ABIFLAGS=call GW2_NATIVELEAF_EXPECT=on)
check nativeleaf both 120 nativeleaf.exe "$nativeleaf"
check nativeleaf-on mine 120 nativeleaf.exe "$nativeleaf" $leafon
check nativeleaf-on-suspendwithoutpoll mine 120 nativeleaf.exe "$nativeleaf" $leafon FEX_SUSPENDWITHOUTPOLL=1

# jdrly/gw2-on-mac#410: FEX_SUSPENDWITHOUTPOLL, under which the ARM64EC JIT emits no doorbell poll
# at block entries, backward jumps or inlined loop headers, and FEXUnixLib wraps Wine's SIGUSR1
# handler to advance interrupted JIT threads out-of-line to the next guest basic-block boundary.
# suspfree.exe runs 1,000 suspends each on call-free conditional-je, unconditional-jmp, lock xaddq,
# rep movsb and cpuid tight loops, plus 200 live GetThreadContext calls and SetThreadContext Rip
# redirection. suspfree-noatomics forces LL/SC instead of LSE on Apple Silicon. Without the switch
# only the jmp-loop and its SetThreadContext case run (stock FEX emits no poll in a call-free
# conditional loop).
suspfree='gw2 test suspfree: passed'
suspfreeon=FEX_SUSPENDWITHOUTPOLL=1
check suspfree both 60 suspfree.exe "$suspfree" GW2_SUSPFREE_EXPECT=jmp-only
check suspfree-on mine 120 suspfree.exe "$suspfree" GW2_SUSPFREE_EXPECT=all $suspfreeon
check suspfree-on-noatomics mine 120 suspfree.exe "$suspfree" GW2_SUSPFREE_EXPECT=all $suspfreeon FEX_HOSTFEATURES=disableatomics
check suspfree-on-engine-like mine 120 suspfree.exe "$suspfree" GW2_SUSPFREE_EXPECT=all $suspfreeon $lookupsoff

# The two rerun sets (jdrly/gw2-on-mac#325), under mine only. Every program whose cases ran again
# under a set of my switches runs once under each:
#   dev          each of my on-or-off switches on: both lookups (#161, #162), the return
#                lookup's (#343), the guest address literals' (#391), the exit's FPCR check
#                at afp (#392), the branch fold's (#395), the return site's suspend check (#389),
#                the flags at calls and returns at both (#390), the lookup cache's unmark
#                before its free (#406), which every thread's end runs, the exit's doorbell
#                from the frame (#407), the rep movsb tail ladder (#393), the bit-test fold (#454),
#                intra-block copy propagation (#455), and the indirect call inline cache (#394).
#                The values of the others that dev-switches.conf sets (128 MB, keep, a fixed L1,
#                disableavx) have cases of their own above.
#   engine-like  both lookups at 0, as the engine's FEX finds blocks. A release build of my app
#                runs the engine's FEX, so this is the path players run.
# Each case is a base case above with the set's variables added, and its label is the base case's
# with the set's name last, which is how engine.zsh's table tells the set. avx runs hidden in
# both. Each set runs Mach9's smoke test and entryfault once, one of them with
# FEX_SMCCHECKS=full: FEX's default mode finds a write into code by the page's fault, full
# checks each block, so each set has both.
dev=(FEX_ENTRYHEADERLOOKUP=1 FEX_DISPATCHERL1LOOKUP=1 $retout $addrlit FEX_EXITFPCRCHECK=afp $foldout $skipret $abiout
  FEX_LOOKUPCACHEUNMARKFIRST=1 $bell $memcpytailon $bittestout $copypropon $icacheon)
enginelike=($lookupsoff)
check smoke-default-dev mine 160 fex.exe "$smoke" $dev
check smoke-smcchecks-full-engine-like mine 160 fex.exe "$smoke" $enginelike FEX_SMCCHECKS=full
stats counters-dev mine 300 counters.exe "$counters" "$counted<1->" $dev
if [[ $which == mine ]]; then counters_check counters-dev '<1->'; fi
stats counters-engine-like mine 300 counters.exe "$counters" "$counted<1->" $enginelike
if [[ $which == mine ]]; then counters_check counters-engine-like '<1->'; fi
codebuf codebuf-unset-dev discard mine $dev
codebuf codebuf-unset-engine-like discard mine $enginelike
stats slots-dev mine 120 slots.exe 'gw2 test slots: passed' 'thread <->: *' $dev
if [[ $which == mine ]]; then slots_check slots-dev; fi
stats slots-engine-like mine 120 slots.exe 'gw2 test slots: passed' 'thread <->: *' $enginelike
if [[ $which == mine ]]; then slots_check slots-engine-like; fi
check tsoqueue-keep-dev mine 150 tsoqueue.exe 'gw2 test tsoqueue: passed' FEX_HARDWARETSOSYSCALLS=keep $dev
check tsoqueue-keep-engine-like mine 150 tsoqueue.exe 'gw2 test tsoqueue: passed' FEX_HARDWARETSOSYSCALLS=keep $enginelike
stats tsocalls-keep-dev mine 300 tsocalls.exe 'gw2 test tsocalls: passed' 'thread <->: *' \
  FEX_HARDWARETSOSYSCALLS=keep GW2_TSOCALLS_ITERATIONS=$tsocalls_iterations $dev
tsocalls_traps tsocalls-keep-dev keep
stats tsocalls-keep-engine-like mine 300 tsocalls.exe 'gw2 test tsocalls: passed' 'thread <->: *' \
  FEX_HARDWARETSOSYSCALLS=keep GW2_TSOCALLS_ITERATIONS=$tsocalls_iterations $enginelike
tsocalls_traps tsocalls-keep-engine-like keep
check singlestep-dev mine 60 singlestep.exe 'gw2 test singlestep: passed' $dev
check singlestep-engine-like mine 60 singlestep.exe 'gw2 test singlestep: passed' $enginelike
if [[ $which == mine ]]; then crash_check crash-dev $dev; fi
if [[ $which == mine ]]; then crash_check crash-engine-like $enginelike; fi
check entryfault-smcchecks-full-dev mine 160 entryfault.exe "$entryfault" $dev FEX_SMCCHECKS=full
check entryfault-engine-like mine 120 entryfault.exe "$entryfault" $enginelike
check_avx_hidden avx-hidden-dev $noavx $dev
check_avx_hidden avx-hidden-engine-like $noavx $enginelike
check retlookup-dev mine 60 retlookup.exe "$retlookup" $dev
check retlookup-engine-like mine 60 retlookup.exe "$retlookup" $enginelike
check ripaddr-dev mine 60 ripaddr.exe "$ripaddr" $dev
check ripaddr-engine-like mine 60 ripaddr.exe "$ripaddr" $enginelike
check foldbranch-dev mine 60 foldbranch.exe "$foldbranch" $dev
check foldbranch-engine-like mine 60 foldbranch.exe "$foldbranch" $enginelike
check callloop-dev mine 60 callloop.exe "$callloop" GW2_CALLLOOP_EXPECT=leaf $dev
check callloop-engine-like mine 60 callloop.exe "$callloop" GW2_CALLLOOP_EXPECT=both $enginelike
check abiflags-dev mine 60 abiflags.exe "$abiflags" $dev
check abiflags-engine-like mine 60 abiflags.exe "$abiflags" $enginelike
check exitbell-dev mine 90 exitbell.exe "$exitbell" $dev
check exitbell-engine-like mine 90 exitbell.exe "$exitbell" $enginelike
check inlinecall-dev mine 60 inlinecall.exe "$inlinecall" GW2_INLINECALL_EXPECT=off $dev
check inlinecall-engine-like mine 60 inlinecall.exe "$inlinecall" GW2_INLINECALL_EXPECT=off $enginelike
check memcpytail-dev mine 60 memcpytail.exe "$memcpytail" $dev
check memcpytail-engine-like mine 60 memcpytail.exe "$memcpytail" $enginelike
check bittestfold-dev mine 60 bittestfold.exe "$bittestfold" $dev
check bittestfold-engine-like mine 60 bittestfold.exe "$bittestfold" $enginelike
check copyprop-dev mine 60 copyprop.exe "$copyprop" $dev
check copyprop-engine-like mine 60 copyprop.exe "$copyprop" $enginelike
check indirectcache-dev mine 120 indirectcache.exe "$indirectcache" $dev
check indirectcache-engine-like mine 120 indirectcache.exe "$indirectcache" $enginelike

# Apple hardware PF/AF (jdrly/gw2-on-mac#397): apflg.exe tests negative-immediate AF, narrow 8/16-bit
# flags, shifts, adcx/adox loop passthrough, ucomiss, repe/repne cmps, popfq, VEH fault recovery,
# a 50ms no-suspend pure spin, and thread suspend/resume (with the infinite pure LOOP self-loop gated
# on GW2_APFLG_LOOP_INFINITE=1). Bare-metal Apple Silicon preserves NZCV[27:26] across preemptions,
# whereas macOS Virtualization.framework (xcode-27 CI VMs, kern.hv_vmm_present=1) corrupts bits 27:26
# on vCPU exits (~1/150ms), so ProbeAPFLG refuses APFLG in a VM unless FEX_GW2_TEST_APFLG_IN_VM=1 is
# set. Under stock Mach9 Wine (cpsr_user_mask 0xf620fc30), even past the VM gate the Wine CPSR probe
# fails closed. Under GW2_APFLG_WINE (my FEX + jdrly/wine's ntdll.so #463 + WINE_HEAT_APFLG=1):
# - apflg-vm-refuse verifies default VM refusal and full software fallback (including spin + suspend);
# - apflg_active_check sets FEX_GW2_TEST_APFLG_IN_VM=1 and GW2_APFLG_SKIP_SPIN=1 so live Apple
#   hardware APFLG activates and exercises all 8 deterministic hardware suites without VM-exit flakes.
apflg='gw2 test apflg: passed'
apflgon=(FEX_HOSTFEATURES=enableapflg)
apflg_in_vm=0
if [[ $(sysctl -n kern.hv_vmm_present 2>/dev/null || echo 0) == 1 ]]; then
  apflg_in_vm=1
fi
apflg_vm_refuse_check() {
  local label=apflg-vm-refuse
  (( apflg_in_vm )) || return 0
  [[ $which == mine && -n ${GW2_APFLG_WINE:-} ]] || return 0
  in_lane $label apflg.exe && in_scope $label $apflgon || return 0
  local aprefix=$work/mine-apflg
  mkdir -p "$aprefix"
  begin_case $label
  if ! "$here/run.zsh" "$GW2_APFLG_WINE" "$aprefix" "$label" 90 "$apflg" "$tests/apflg.exe" \
    WINE_HEAT_APFLG=1 WINE_HEAT_EXE=apflg.exe $apflgon FEX_SILENTLOG=0 WINEDEBUG=; then
    failed+=1
    return 0
  fi
  if [[ -f $aprefix/$label.log ]] && \
     tr -d '\r' <"$aprefix/$label.log" | grep -F 'FEX: APFLG requested in a virtual machine' >/dev/null && \
     ! tr -d '\r' <"$aprefix/$label.log" | grep -F 'FEX: Using Apple hardware PF/AF (APFLG)' >/dev/null; then
    print "ok    $label: APFLG refused in VM and fell back cleanly"
  else
    print "FAIL  $label: expected VM refusal log without APFLG activation in $aprefix/$label.log"
    failed+=1
  fi
}
apflg_active_check() {
  local label=$1
  shift
  [[ $which == mine && -n ${GW2_APFLG_WINE:-} ]] || return 0
  in_lane $label apflg.exe && in_scope $label $apflgon "$@" || return 0
  local aprefix=$work/mine-apflg
  local -a vm_env=()
  if (( apflg_in_vm )); then
    vm_env=(FEX_GW2_TEST_APFLG_IN_VM=1 GW2_APFLG_SKIP_SPIN=1)
  else
    vm_env=(GW2_APFLG_LOOP_INFINITE=1)
  fi
  mkdir -p "$aprefix"
  begin_case $label
  if ! "$here/run.zsh" "$GW2_APFLG_WINE" "$aprefix" "$label" 90 "$apflg" "$tests/apflg.exe" \
    WINE_HEAT_APFLG=1 WINE_HEAT_EXE=apflg.exe $vm_env \
    $apflgon FEX_SILENTLOG=0 WINEDEBUG= "$@"; then
    failed+=1
    return 0
  fi
  if [[ -f $aprefix/$label.log ]] && tr -d '\r' <"$aprefix/$label.log" | grep -F 'FEX: Using Apple hardware PF/AF (APFLG)' >/dev/null; then
    print "ok    $label: APFLG activated on Apple hardware"
  else
    print "FAIL  $label: expected 'FEX: Using Apple hardware PF/AF (APFLG)' in $aprefix/$label.log"
    failed+=1
  fi
}
check apflg-default both 90 apflg.exe "$apflg"
check apflg-on mine 90 apflg.exe "$apflg" $apflgon
check apflg-log mine 90 apflg.exe "$apflg" FEX_GW2_TEST_APFLG_IN_VM=1 $apflgon FEX_SILENTLOG=0 WINEDEBUG=
if [[ $which == mine ]]; then report apflg-fallback-stock-wine apflg-log '*FEX: Wine does not preserve APFLG NZCV bits*'; fi
apflg_vm_refuse_check
apflg_active_check apflg-active
tightcas=(GW2_APFLG_TIGHT_CAS=1 FEX_TIGHT_CAS=1)
check tight-cas mine 40 apflg.exe "$apflg" $tightcas
check tight-cas-llsc mine 40 apflg.exe "$apflg" $tightcas FEX_HOSTFEATURES=disableatomics
apflg_active_check apflg-active-tight-cas $tightcas
apflg_active_check apflg-active-tight-cas-llsc $tightcas FEX_HOSTFEATURES=enableapflg,disableatomics
check flags-fallthrough mine 90 apflg.exe "$apflg" GW2_APFLG_INLINE_FLAGS=1 $fallthrough
apflg_active_check apflg-active-fallthrough GW2_APFLG_INLINE_FLAGS=1 $fallthrough
check apflg-dev mine 90 apflg.exe "$apflg" $dev $apflgon
apflg_active_check apflg-active-dev $dev
check apflg-engine-like mine 90 apflg.exe "$apflg" $enginelike

# The inline set (jdrly/gw2-on-mac#408, #456), under mine only: the dev set with FEX_INLINECALLS=64,
# FEX_INLINERETELIDE=1 and no list, so every direct call to a callee that qualifies inlines and safe
# single-site leaves elide their return check, in these programs and in the CRT code under them. The
# programs whose checks don't depend on where a block starts or polls run again with it.
# callloop.exe doesn't: its leaf inlines, and its suspends land at the loop's top.
inlineset=($dev FEX_INLINECALLS=64 $retelide)
check smoke-default-inline mine 160 fex.exe "$smoke" $inlineset
check entryfault-inline mine 120 entryfault.exe "$entryfault" $inlineset
check retlookup-inline mine 60 retlookup.exe "$retlookup" $inlineset
check ripaddr-inline mine 60 ripaddr.exe "$ripaddr" $inlineset
check foldbranch-inline mine 60 foldbranch.exe "$foldbranch" $inlineset
check abiflags-inline mine 60 abiflags.exe "$abiflags" $inlineset
check singlestep-inline mine 60 singlestep.exe 'gw2 test singlestep: passed' $inlineset
check exitbell-inline mine 90 exitbell.exe "$exitbell" $inlineset
check inlinecall-inline mine 60 inlinecall.exe "$inlinecall" GW2_INLINECALL_EXPECT=inlined $inlineset
check memcpytail-inline mine 60 memcpytail.exe "$memcpytail" $inlineset
check bittestfold-inline mine 60 bittestfold.exe "$bittestfold" $inlineset
check copyprop-inline mine 60 copyprop.exe "$copyprop" $inlineset
check indirectcache-inline mine 120 indirectcache.exe "$indirectcache" $inlineset
check apflg-inline mine 90 apflg.exe "$apflg" $inlineset $apflgon
apflg_active_check apflg-active-inline $inlineset

# The poll-free suspend set (jdrly/gw2-on-mac#410), under mine only: the dev set with
# FEX_SUSPENDWITHOUTPOLL=1, plus FEX_INLINECALLS=64 and FEX_INLINERETELIDE=1 on the inline cases.
# Runs suspfree.exe (all seven cases including call-free conditional, lock, rep movsb and cpuid
# loops), callloop.exe (with GW2_CALLLOOP_EXPECT=any covering direct and indirect call loops at any
# safe boundary), indirectcache.exe, and the core interaction programs (smoke, faults, single-step,
# native exits, inline calls, memcpytail, folded branches, bit-test fold, copy propagation).
suspfreeset=($dev $suspfreeon)
check smoke-default-suspfree mine 160 fex.exe "$smoke" $suspfreeset
check suspfree-dev mine 120 suspfree.exe "$suspfree" GW2_SUSPFREE_EXPECT=all $suspfreeset
check suspfree-inline mine 120 suspfree.exe "$suspfree" GW2_SUSPFREE_EXPECT=all $inlineset $suspfreeon
check callloop-suspfree mine 60 callloop.exe "$callloop" GW2_CALLLOOP_EXPECT=any $suspfreeset
check entryfault-suspfree mine 120 entryfault.exe "$entryfault" $suspfreeset
check singlestep-suspfree mine 60 singlestep.exe 'gw2 test singlestep: passed' $suspfreeset
check exitbell-suspfree mine 90 exitbell.exe "$exitbell" $suspfreeset
check foldbranch-suspfree mine 60 foldbranch.exe "$foldbranch" $suspfreeset
check retlookup-suspfree mine 60 retlookup.exe "$retlookup" $suspfreeset
check ripaddr-suspfree mine 60 ripaddr.exe "$ripaddr" $suspfreeset
check abiflags-suspfree mine 60 abiflags.exe "$abiflags" $suspfreeset
check inlinecall-fallthrough-suspfree mine 60 inlinecall.exe "$inlinecall" GW2_INLINECALL_EXPECT=any $inlineset FEX_INLINECALLS_FALLTHROUGH=1 $suspfreeon
check inlinecall-suspfree mine 60 inlinecall.exe "$inlinecall" GW2_INLINECALL_EXPECT=any $inlineset $suspfreeon
check memcpytail-suspfree mine 60 memcpytail.exe "$memcpytail" $suspfreeset
check bittestfold-suspfree mine 60 bittestfold.exe "$bittestfold" $suspfreeset
check copyprop-suspfree mine 60 copyprop.exe "$copyprop" $suspfreeset
check indirectcache-suspfree mine 120 indirectcache.exe "$indirectcache" $suspfreeset
check cfgdispatch-suspfree mine 60 cfgdispatch.exe "$cfgdispatch" $suspfreeset $cfgfoldon
check apflg-suspfree mine 90 apflg.exe "$apflg" GW2_APFLG_LOOP_INFINITE=1 $suspfreeset $apflgon
apflg_active_check apflg-active-suspfree $suspfreeset
