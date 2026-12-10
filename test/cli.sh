#!/bin/sh
#
# cli.sh - end-to-end tests for invar 
#
# Runs the example binaries and checks exit codes and output. Covers argument
# parsing, pattern selection, --once, SEED:ITER, and the reproduce round trip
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
shows "iteration 0" "$B/failures" -s 0x1234
hides "iteration -1" "$B/failures" -s 0x1234

shows "discards: 100" "$B/failures" -s 0x1234
shows "flaky" "$B/failures" -s 0x1234

# once 

expect 0 "$B/bst" --trials 20 --once insert_find
expect 0 "$B/bst" -t 20 --once insert_find -s 0x10:3
expect 2 "$B/bst" --once
expect 2 "$B/bst" --once a b
expect 2 "$B/bst" --once 'insert_*'

# SEED:ITER 

# :n requires --once, whatever the option order.
expect 2 "$B/bst" -s 0x10:3
shows "requires --once" "$B/failures" -s 0x1:5
expect 0 "$B/failures" -s 0xdeadbeef:0 --once cut_list

# Iteration 0 is a real iteration, not "unset".
expect 0 "$B/failures" --once cut_list -s 0xdeadbeef:0

# :n runs exactly one trial, even when -t asks for more.
shows "discards: 1" "$B/failures" --once must_give_up -s 0x1:5
shows "discards: 1" "$B/failures" --once must_give_up -s 0x1:5 -t 50

# reproduce round trip 

# A --once run reports the failing iteration; :n replays it with the same
# shrunk counterexample, and a passing iteration stays passing.
expect 1 "$B/failures" --once must_fail_later -s 0x185c7f2cfe9f35cc
shows "iteration 135" "$B/failures" --once must_fail_later -s 0x185c7f2cfe9f35cc
shows "a = 250" "$B/failures" --once must_fail_later -s 0x185c7f2cfe9f35cc:135
expect 0 "$B/failures" --once must_fail_later -s 0x185c7f2cfe9f35cc:3
shows "iteration 32" "$B/failures" --once cut_list -s 0xdeadbeef:32

# invalid arguments 

expect 2 "$B/bst" -s 0
expect 2 "$B/failures" -s xyz
expect 2 "$B/bst" --once insert_find -s 0x10:
expect 2 "$B/bst" --once insert_find -s 0x10:-1
expect 2 "$B/failures" --once cut_list -s 0x1:abc
expect 2 "$B/bst" -t 0
expect 2 "$B/bst" -t 300abc
expect 2 "$B/bst" -r 0
expect 2 "$B/bst" -r abc

# once globbing

expect 1 "$B/failures" --once 'cut_*'
expect 1 "$B/failures" --once cut_list
expect 0 "$B/bst" --once 'delete_f*'
expect 2 "$B/bst" --once 'insert_*'
shows "'insert_*' matched 3 properties" "$B/bst" --once 'insert_*'

# process ending classification

shows "signal:   Aborted" "$B/failures" -s 0x1234
shows "exited:   predicate exited early with code 0" "$B/failures" -s 0x1234

# once rerun

shows "a = 11" "$B/failures" --once dependent_word
hides "rerun:" "$B/failures" --once dependent_word

# counterexample values

shows "a = 10" "$B/failures" --once two_relevant_words -s 0x1234
shows "b = 100" "$B/failures" --once two_relevant_words -s 0x1234
shows "a = 11" "$B/failures" --once irrelevant_word -s 0x1234
shows "b = 0" "$B/failures" --once irrelevant_word -s 0x1234
shows "a = 11" "$B/failures" --once dependent_word -s 0x1234
shows "b = 0" "$B/failures" --once dependent_word -s 0x1234
shows "n = 1, a = 251" "$B/failures" --once cut_list -s 0x1234

if [ "$fail" = 0 ]; then
  echo "cli: $cases cases passed"
else
  exit 1
fi
