# invar

[![CI](https://codeberg.org/xelphif/invar/actions/workflows/check.yaml/badge.svg)](https://codeberg.org/xelphif/invar/actions)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue)](LICENSE)
[![C23](https://img.shields.io/badge/C-23-blue)](#building)
[![Platform: Linux](https://img.shields.io/badge/platform-Linux-lightgrey)](#building)

Simple property-based testing framework for small C projects, inspired by works like QuickCheck and Hypothesis. It uses a choice sequence implementation for internal shrinking with each property and shrinking pass isolated in a forked child process.

## Example

To define a property, we include `invar.h` and use the provided convenience macros and functions to construct our predicate:

```C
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

We can also define generators, which allow for generation of more complex data types:

```C
#include <stdlib.h>

void vec_free(void *v) {
  free(v);
}

INVAR_GENERATOR(void *, genv3) {
  int *v = malloc(sizeof(int) * 3);
  invar_defer(ctx, vec_free, v); // Defer to free after property trial

  for (int i = 0; i < 3; i++)
    v[i] = invar_draw_range(ctx, 0, 100);

  return v;
}

INVAR_PROPERTY(vec_lt_100) {
  int *v = genv3(ctx);

  for (int i = 0; i < 3; i++)
    if (v[i] > 50) return false;

  return true;
}
```

Where `invar_defer` pushes our free callback to a LIFO stack to cleanup after our predicate has executed. Once we have our structures and predicates defined, we can register them to our property table, set up our specification, and instruct the harness to verify:

```C
struct invar_property props[] = {
  INVAR_PROP(commutativity),
  INVAR_PROP(vec_lt_100, .iterations = 50),
  {0},
};

struct invar_specification spec = {
  .name = "hello_world",
  .props = props,
};

INVAR_VERIFY(&spec)
```

`invar` will then generate data based on the generators we have defined, and test our predicates. If we find failing inputs, then by default, invar will attempt to shrink our inputs as much as it can (given that our predicates/generators are deterministic).

Running the `hello_world` specification with seed `0xdeadbeefdeadbeef` and `invar_note(ctx, "v = [%d, %d, %d]", …)` invoked from the `vec_lt_100` predicate yields:

```
Verifying 'hello_world' specification with seed 0xdeadbeefdeadbeef
  OK   commutativity
  FAIL vec_lt_100
       seed:    0x48758ca8f45cd2f1, iteration 0

       counterexample:
         v = [51, 0, 0]

  **** summary
       passed:  1
       failed:  1
       skipped: 0
       total:   2
```

The harness found the local minimal failing example (which is just a vector with one element over 50) and reported it to us as instructed by `invar_note`. It is important to note that as of now, the harness will find a *local minimum* since `reduce` uses a binary search (i.e. if a property fails at a specific number such as 25, it may not find that number with the current implementation).

A fleshed out example is available in [example/bst.c](example/bst.c).

## Building

`invar` targets the C23 standard, POSIX, and Linux. To build, you can simply copy invar.h and invar.c into your project and write a specification, or you can use the Makefile provided to test it should you clone the repo.

## Usage

Once we have written our specification and built it, we can invoke `invar` via the terminal:

```
$ ./spec
```

Once invoked, `invar` will verify each property according to the specification. The harness will return 0 if the specification was verified, 1 if there was a failure or a property that gave up, and 2 for usage errors from the command line. As of now, `invar` does support a handful of command line flags:

```
$ ./spec -h
Usage: ./spec [OPTIONS]
  -h | --help                 display this message

  -s | --seed <num>           set seed for specification
  -i | --iterations <num>     set iterations for specification

       --no-fork              do not run in a child process
```

### Reproducing failures

These flags allow us to reproduce failures reported by earlier runs using the seed in the header. Each property's seed is derived from the base seed using a hash of the property's name, so adding or removing properties does not affect the seed derivation.

```
$ ./spec
Verifying 'hello_world' specification with seed 0xdeadbeefdeadbeef
...
$ ./spec -s 0xdeadbeefdeadbeef
```

## Writing properties

`invar` provides a handful of amenities to aid in writing our predicates and generators. For instance, `invar_note` allows us to view our failing inputs:

```C
INVAR_PROPERTY(note_test) {
  int a = invar_draw_range(ctx, 1, 10);

  invar_note(ctx, "a = %d", a);

  return !a;
}
```

Where `invar_note` only runs on a final printing run once we have located our shrunken inputs. This property would print the lowest failing value of a, which would be 1.

When a generator overruns the tape, the tape only returns zero. Consequently, it is crucial that we design our generators to treat zeroes as termination (e.g. a list stops adding elements or a tree stops branching). In the event that one is unsure whether a generator will halt or not, we can set the `.timeout` option on our properties to put a time limit (in seconds) for the trial (failing the property if it exceeds).

We must take care in ensuring our predicates and generators adhere to this property of monotonicity in order to ensure the best possible performace from the shrinker.

## Configuration

Each property also allows a certain amount of configuration:

```C
prop.cfg = {
  .seed       = SEED,  // we can pin the seed of a specific property
  .iterations = NUM,   // we can also increase/decrease the number of trials
  .replays    = NUM,   // we can scale/disable our shrinking and flakiness trials
  .capacity   = NUM,   // we can scale the amount of words in our choice sequence
  .inprocess  = BOOL,  // we can disable isolation entirely
  .timeout    = NUM,   // we can set a timeout to kill trials that hang
}
```

Of course, we must keep in mind that disabling process isolation will crash the harness in the event of a catastrophic failure within a predicate. The same goes for properties that use alarms if isolation is disabled.

Most configuration options inherit a default if they are set to zero, while replays can be outright disabled by setting `.replays` to -1. This is subject to change.

## Limitations

The facilities provided by the library are still rather basic. Ideally it would provide float and signed integer primitives, and improve various facets of the generation and shrinking experience (such as combinators and actual uniform draws). The harness is also nonportable outside of Linux/POSIX systems.

## License

MIT. See [LICENSE](LICENSE).
