#!/bin/sh
#
# cli.sh - end-to-end tests for invar 
#
# Runs the example binaries and checks exit codes and output. Covers argument
# parsing, pattern selection, single selections, SEED:ITER, and the reproduce round trip
# (a printed seed and iteration lead back to the same counterexample).
#
# usage: test/cli.sh [bindir]      (default: bin)
#
# Exit codes: 
#   0 all properties passed 
#   1 property failed
#   2 usage error

GREP="grep -Fq"

B=${1:-bin}
fail=0
cases=0

# expect EXIT CMD...      the command exits with EXIT
expect() {
  want=$1; shift; cases=$((cases + 1))
  out=$("$@" 2>&1); got=$?
  if [ "$got" != "$want" ]; then
    echo "FAIL exit $got, wanted $want: $*"
    echo "$out" | head -3 | sed 's/^/    /'
    fail=1
  fi
}

# shows PATTERN CMD...    the output contains PATTERN
shows() {
  pat=$1; shift; cases=$((cases + 1))
  out=$("$@" 2>&1)
  if ! printf '%s\n' "$out" | $GREP -- "$pat"; then
    echo "FAIL missing '$pat': $*"
    fail=1
  fi
}

# hides PATTERN CMD...    the output does not contain PATTERN
hides() {
  pat=$1; shift; cases=$((cases + 1))
  out=$("$@" 2>&1)
  if printf '%s\n' "$out" | $GREP -- "$pat"; then
    echo "FAIL unexpected '$pat': $*"
    fail=1
  fi
}

for bin in bst failures; do
  if [ ! -x "$B/$bin" ]; then
    echo "cli.sh: $B/$bin not found; build the examples first" >&2
    exit 2
  fi
done

# every failing example in a single run, as some of them take a while to shrink
all=$("$B/failures" -s 0x1234 2>&1)

# plain runs and pattern selection 

expect 0 "$B/bst" -t 20
expect 0 "$B/bst" -t 20 'insert_*' delete_find
shows "patterns: insert_*, delete_find" "$B/bst" -t 5 'insert_*' delete_find
expect 2 "$B/bst" typo
expect 2 "$B/bst" insert_valid delte

# The header reports the run's seed.
shows "seed: 0x0000000000000abc" "$B/bst" -t 5 -s 0xabc 'insert_*'
hides "seed: 0x0000000000000000" "$B/bst" -t 5

# A plain run starts at iteration 0 and never reports the -1 sentinel.
shows "iteration 0" echo "$all"
hides "iteration -1" echo "$all"

shows "discards: 1000" echo "$all"
shows "flaky" echo "$all"

# SEED:ITER 

expect 0 "$B/bst" -s 0x10:3
expect 1 "$B/failures" -s 0x1:5
expect 1 "$B/failures" must_give_up
shows "2 passed, 1 failed, 1 skipped, 0 errored" "$B/failures" must_pass must_defer must_abort 'must_give*'
expect 0 "$B/bst" insert_find -s 0x10:2147483647
expect 0 "$B/bst" insert_find -s 0x10:18446744073709551615
expect 0 "$B/failures" -s 0xdeadbeef:1 cut_list

# :n runs exactly one trial, even when -t asks for more.
shows "discards: 1" "$B/failures" must_give_up -s 0x1:5
shows "discards: 1" "$B/failures" must_give_up -s 0x1:5 -t 50

# A single property run reports the failing iteration; :n replays it with the same
# shrunk counterexample, and a passing iteration stays passing.
expect 1 "$B/failures" must_fail_later -s 0xdeadbeef
shows "iteration 15" "$B/failures" must_fail_later -s 0xdeadbeef
shows "a = 250" "$B/failures" must_fail_later -s 0xdeadbeef:15
expect 0 "$B/failures" must_fail_later -s 0xdeadbeef:3
shows "iteration 32" "$B/failures" cut_list -s 0xdeadbeef:32

# the last seed wins, without the iteration of an earlier one
shows "0x00000000deadbeef, iteration 0" "$B/failures" cut_list -s 0x1:5 -s 0xdeadbeef

# a structure has the same size again when its iteration is run on its own
for trials in "" "-t 300"; do
  rerun=$("$B/failures" 'must_fail_lon*' -s 0x1234 $trials | sed -n 's/.*rerun: //p')
  expect 1 $rerun
  shows "n = 18" $rerun
done
shows ":" echo "$rerun"
shows "-t 300" echo "$rerun"
shows "-t 1000" echo "$all"

# invalid arguments 

expect 2 "$B/bst" -s 0
expect 2 "$B/failures" -s xyz
expect 2 "$B/bst" insert_find -s 0x10:
expect 2 "$B/bst" insert_find -s 0x10:-1
expect 2 "$B/failures" cut_list -s 0x1:abc
expect 2 "$B/bst" -t 0
expect 2 "$B/bst" -t 300abc
expect 2 "$B/bst" -t 99999999999
expect 2 "$B/bst" -t 99999999999999999999999
expect 2 "$B/bst" -r 0
expect 2 "$B/bst" -r abc
expect 0 "$B/bst" -r 3 insert_find
expect 2 "$B/bst" --unknown
expect 2 "$B/bst" insert_find --load="AAAAAAAAAAA=" -s 0x10
expect 2 "$B/bst" insert_find --load="AAAA"
shows "bad base64 string" "$B/bst" insert_find --load="AAAAAAAAAAAAAAAA"

# without a child, an abort is ours
expect 0 "$B/bst" --no-fork
expect 134 sh -c "exec $B/failures --no-fork must_abort"

# version
expect 0 "$B/bst" --help
expect 0 "$B/bst" --version
shows "invar $(sed -n 's/.*INVAR_VERSION "\(.*\)"/\1/p' include/invar.h)" "$B/bst" --version

# color, which never ends up in a pipe or a file
expect 0 "$B/bst" -t 5 --no-color
hides "$(printf '\033')" echo "$all"

# globbing
expect 2 "$B/failures" foobar*
shows "no properties match" "$B/failures" foobar*

# process ending classification

shows "signal: Aborted" echo "$all"
shows "exited: early with code 0" echo "$all"

# single rerun

shows "a = 11" "$B/failures" dependent_word
hides "rerun:" "$B/failures" dependent_word

# counterexample values

shows "a = 10" "$B/failures" two_relevant_words -s 0x1234
shows "b = 100" "$B/failures" two_relevant_words -s 0x1234
shows "a = 11" "$B/failures" irrelevant_word -s 0x1234
shows "b = 0" "$B/failures" irrelevant_word -s 0x1234
shows "a = 11" "$B/failures" dependent_word -s 0x1234
shows "b = 0" "$B/failures" dependent_word -s 0x1234
shows "n = 1, a = 251" "$B/failures" cut_list -s 0x1234

# dump and load
shows "+gAAAAAAAAA=" "$B/failures" must_fail_later --load="+gAAAAAAAAA=" --dump
shows "AQAAAAAAAAD7AAAAAAAAAA==" "$B/failures" cut_list --dump
hides "cut_list" "$B/failures" cut_list --dump
shows "flaky" "$B/failures" must_be_flaky --dump
shows "discards: 1000" "$B/failures" must_give_up --dump

expect 2 "$B/failures" *_word --dump
shows "dump/load operations require a single property selection" "$B/failures" *_word --dump
expect 2 "$B/failures" *_word --load ""
shows "dump/load operations require a single property selection" "$B/failures" *_word --load=""
shows "load with no tape" "$B/failures" cut_list --load=""

if [ "$fail" = 0 ]; then
  echo "cli: $cases cases passed"
else
  exit 1
fi
