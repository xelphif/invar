# invar

[![CI](https://codeberg.org/xelphif/invar/actions/workflows/check.yaml/badge.svg)](https://codeberg.org/xelphif/invar/actions)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue)](LICENSE)
[![C23](https://img.shields.io/badge/C-23-blue)](#building)
[![Platform: Linux](https://img.shields.io/badge/platform-Linux-lightgrey)](#building)

A simple property-based testing framework for small C projects, inspired by works like QuickCheck and Hypothesis. Rather than testing a function against individual cases, we state a property that must hold for every input, and `invar` searches for an input that violates it.

- **Internal shrinking.** Every random draw is recorded on a tape (a *choice sequence*). We shrink the tape instead of the generated value, so our generators shrink without any extra code.
- **Process isolation.** Trials and shrink attempts run in forked child processes, so a predicate that crashes, exits, or hangs (given a timeout) is reported like any other failure.
- **Reproducible failures.** Each failure is reported with a seed, an iteration, and the command that runs it again.

## Example

To define a property, we include `invar.h` and use the provided macros and functions to construct our predicate:

```C
#include <stdlib.h>

#include "invar.h"

int add(int a, int b) {
  return a + b;
}

INVAR_PROPERTY(commutativity) {
  int a = invar_draw_u8(ctx);
  int b = invar_draw_u8(ctx);

  return add(a, b) == add(b, a);
}
```

We can also define generators, which allow for the generation of more complex data types:

```C
INVAR_GENERATOR(int *, genv3) {
  int *v = malloc(sizeof(int) * 3);
  invar_defer(ctx, NULL, v); // free v once the trial is over

  for (int i = 0; i < 3; i++)
    v[i] = invar_draw_range(ctx, 0, 100);

  return v;
}

INVAR_PROPERTY(vec_le_50) {
  int *v = genv3(ctx);

  invar_note(ctx, "v = [%d, %d, %d]", v[0], v[1], v[2]);

  for (int i = 0; i < 3; i++)
    if (v[i] > 50) return false;

  return true;
}
```

Where `invar_defer` pushes a cleanup callback to a LIFO stack which is unwound after our predicate has returned (`NULL` defaults to `free`), and `invar_note` describes the input for the final report. The property `vec_le_50` is false by design, since our generator draws values up to 100.

Once we have our generators and predicates defined, we register the properties in a table, set up our specification, and instruct the harness to verify it:

```C
struct invar_property props[] = {
  INVAR_PROP(commutativity),
  INVAR_PROP(vec_le_50, .trials = 50),
  {0},
};

struct invar_specification spec = {
  .name  = "hello_world",
  .props = props,
};

INVAR_VERIFY(&spec)
```

Running the specification with `-s 0xdeadbeefdeadbeef` yields:

```
Verifying 'hello_world' (seed: 0xdeadbeefdeadbeef)
OK   commutativity
FAIL vec_le_50
     seed: 0xe6c25224bf8ba440, iteration 0
     |  v = [0, 0, 51]
     rerun: ./spec vec_le_50 -s 0xe6c25224bf8ba440:0 -t 50

1 passed, 1 failed, 0 skipped, 0 errored
```

The harness found a failing vector and shrank it until two elements were zero and the third was 51, the smallest value that violates our property.

A fleshed out example is available in [example/bst.c](example/bst.c).

## Building

`invar` targets C23 and Linux. To use it, we copy [include/invar.h](include/invar.h) and [src/invar.c](src/invar.c) into our project and compile them alongside our specification:

```
$ cc -std=gnu23 -o spec spec.c invar.c
```

The `-std=gnu23` flag requires GCC 14 or Clang 18, or later. On GCC 13, we can use `-std=gnu2x` instead.

Should we clone the repository, the Makefile builds the examples and runs the tests:

```
$ make            # build the examples into bin/
$ make run-bst    # build and run example/bst.c
$ make test cli   # run the unit and command line tests
$ make ci         # run the checks used in CI, under ASan and UBSan
```

On GCC 13, we append `CSTD=-std=gnu2x` to any of these.

## Usage

Running the executable verifies every property in the specification. We can also select properties by name or by glob pattern:

```
$ ./spec
$ ./spec commutativity
$ ./spec 'vec_*'
```

| Option | Description |
| --- | --- |
| `-s`, `--seed <hex>[:<num>]` | set the seed, and optionally run only the given iteration |
| `-t`, `--trials <num>` | set the number of trials |
| `-r`, `--replays <num>` | set the number of determinism replays |
| `-d`, `--dump` | print the shrunken choice sequence in base64 |
| `-l`, `--load <base64>` | run a property on a dumped choice sequence |
| `--no-fork` | do not run in a child process |
| `--no-color` | do not color the report |
| `-h`, `--help` | display the help message |
| `--version` | display the version of `invar` |

Both `--dump` and `--load` require a single property name, and `--load` cannot be combined with `--seed`. If there is no tape to dump, the report on stderr explains why.

The exit code is 0 if every property passed, 1 if any property did not, and 2 for command line errors. Each property is reported with one of the following:

| Status | Meaning |
| --- | --- |
| `OK` | the property held for every trial |
| `FAIL` | the predicate returned false, crashed, or exited early |
| `SKIP` | the harness gave up, since too many trials ran out of tape |
| `ERR` | the child process exited abnormally after the predicate returned (e.g. a sanitizer found a leak) |

A leak is only noticed when a child process exits, after many trials. The harness then looks for a single trial that causes the error, and shrinks it as it would any other failure. If it takes several trials to cause the error, the report has no counterexample. An expected signal ends the process before it can look for leaks, so any leak before it goes unnoticed.

Verdicts and names are colored if the report goes to a terminal. We can turn this off with `--no-color` or by setting `NO_COLOR` in the environment, and it is off if `TERM` is unset or `dumb`.

### Reproducing failures

The `rerun` line of a failure gives us the command that reproduces it:

```
$ ./spec vec_le_50 -s 0xe6c25224bf8ba440:0 -t 50
```

This seed belongs to the property itself, and differs from the seed in the header. Each property's seed is derived from the header's seed and a hash of the property's name, so adding or removing properties does not affect the others. To repeat an entire run, we pass the seed in the header without a property name:

```
$ ./spec -s 0xdeadbeefdeadbeef
```

An iteration on its own runs a single trial, but structures are as large as they would be in a full run. The `rerun` line therefore includes the number of trials.

A seed only reproduces a failure while our generators and the number of trials remain the same. We can also save the shrunken choice sequence itself and load it later:

```
$ ./spec vec_le_50 -s 0xe6c25224bf8ba440:0 --dump
AAAAAAAAAAAAAAAAAAAAADMAAAAAAAAA
$ ./spec vec_le_50 --load AAAAAAAAAAAAAAAAAAAAADMAAAAAAAAA
```

## Writing properties

Predicates and generators draw their data from the following:

| Function | Draws |
| --- | --- |
| `invar_draw_u8`, `_u16`, `_u32`, `_u64` | an unsigned integer over the full range of the type |
| `invar_draw_i8`, `_i16`, `_i32`, `_i64` | a signed integer over the full range of the type |
| `invar_draw_range(ctx, min, max)` | an integer in `[min, max]` |
| `invar_draw_float(ctx, min, max)` | a finite `double` in `[min, max]` |
| `invar_draw_bool(ctx)` | a boolean |
| `invar_draw_more(ctx, i, max)` | whether to add another element after the first `i`, up to `max` |
| `invar_draw_bernoulli(ctx, p)` | `true` with a probability of `p` percent, where 0 and 100 are certain |

Wide ranges favor their ends. Each end of a range with more than 64 values is drawn about once every 16 times, since that is where off-by-one errors and overflows are found. Narrow ranges are uniform, so picking an operation from a table does not favor the first and the last.

### Structures

We build a structure by asking for each element whether there should be another:

```C
for (size_t i = 0; invar_draw_more(ctx, i, 100); i++)
  push(stack, invar_draw_u8(ctx));
```

The length is limited to a part of the maximum, which grows over the first three quarters of the trials and stays at the maximum for the rest. We therefore see a simple failure before a complex one. Below that limit, each length is equally likely.

Drawing the length first works as well, but the shrinker is then unable to remove elements from the middle of the structure.

### Rules

In order for the harness to shrink and reproduce our failures, we must take care that our predicates and generators adhere to the following:

- **They are deterministic.** All randomness must come from `ctx`, and each draw should be a statement of its own. C does not specify the order in which arguments and initializers are evaluated, so `f(draw(ctx), draw(ctx))` may differ between compilers. Before shrinking, the harness replays a failure to test this, and reports the property as flaky without shrinking it if the outcome changes.
- **Zero is the simplest choice.** The shrinker lowers draws towards zero, and a tape that has run out returns only zeroes. A draw of zero should therefore terminate a structure (e.g. a list stops adding elements or a tree stops branching), otherwise a generator may never halt.
- **Smaller draws yield simpler values.** The shrinker lowers a word with a binary search, which works best when a failure at some value implies a failure at every larger one. Signed draws shrink towards zero, and prefer a positive integer over a negative one. Floats prefer whole numbers as well.

Consequently, a counterexample is a *local* minimum: the shrinker could not simplify it any further, but a simpler one may exist.

Each failing candidate of a predicate that hangs takes the entire timeout. The harness therefore stops replaying a failure after 10 seconds, and stops shrinking it after another 10. If it did not finish, the report says so and holds the simplest counterexample found until then.

Notes are recorded only on the final replay of a counterexample, so `invar_note` may be called freely within a predicate.

### Conveniences

| Name | Effect |
| --- | --- |
| `INVAR_PICK(array)` | draws an element of `array` |
| `INVAR_CHECK(expr)` | fails the property if `expr` is false, and notes the expression |
| `invar_alloc(ctx, size)` | allocates zeroed memory that is freed after the trial |

`INVAR_CHECK` returns from the function it is used in, which must return `bool` and have the context in scope as `ctx`. We must therefore keep it out of blocks that cannot be left early, such as `fz_try` in MuPDF. There, we store the result and check it after the block.

### Expecting a signal

Some operations must refuse to continue, e.g. popping from an empty stack. We call `invar_expect` right before such an operation, and from then on the only way for the trial to pass is by receiving that signal:

```C
INVAR_PROPERTY(pop_empty_aborts) {
  struct stack *s = genstack(ctx);
  clear(s);

  invar_expect(ctx, SIGABRT);
  pop(s);

  return false; // not reached, returning is always a failure
}
```

A signal before the call is still a failure, so a broken generator cannot pass for a working check. The operation's output to `stderr` is hidden, except when replaying the final counterexample.

There are a few things to keep in mind:

- `SIGABRT` tells us that the operation noticed the misuse. `SIGSEGV` may as well mean that it went out of bounds.
- `SIGALRM` cannot be expected, since it is how a trial times out.
- Sanitizers turn signals such as `SIGSEGV` into a report of their own. We must also leave out `abort_on_error=1`, since their reports would look like an abort we expected.
- This does not work without process isolation.

## Configuration

Each property can be configured in the property table. The same options can be set for an entire specification through its `.cfg` member:

```C
struct invar_property props[] = {
  INVAR_PROP(commutativity, .trials = 1000),
  INVAR_PROP(vec_le_50, .timeout = 2),
  {0},
};

struct invar_specification spec = {
  .name  = "hello_world",
  .props = props,
  .cfg   = { .trials = 500 },
};
```

| Option | Default | Description |
| --- | --- | --- |
| `.seed` | random | pin the seed |
| `.trials` | 1000 | number of trials that must pass |
| `.replays` | 10 | number of replays used to test determinism, where -1 disables both the test and shrinking |
| `.capacity` | 8192 | maximum number of draws in a single trial |
| `.inprocess` | `false` | run without forking a child process |
| `.timeout` | none | seconds before a trial, deferred functions included, is killed and reported as a failure |

An option that is left at zero is inherited: command line flags take precedence over the property, then the specification, then the defaults. The exception is a seed pinned on a property, which `-s` overrides only when we select that property by name.

We must keep in mind that without process isolation, a crash or a timeout within a predicate takes down the entire harness. A predicate that calls `exit` ends it as well, and `exit(0)` looks as if every property passed.

## Limitations

- Floats are always finite, and there are no generator combinators.
- Draws are not uniform, and there is no way to ask for one that is. Bounded draws also use a modulo.
- The harness is not portable outside of Linux/POSIX systems.

## License

MIT. See [LICENSE](LICENSE).
