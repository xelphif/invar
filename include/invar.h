/*
 * Copyright (c) 2026 Joshua Quiroz
 * SPDX-License-Identifier: MIT
 */

#ifndef INVAR_H
#define INVAR_H

/* Projects hold a copy of invar, so this tells which one they have. */
#define INVAR_VERSION "0.1.0"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * configuration
 *   seed:       use a specific seed value
 *   trials:     the amount of trials to attempt for a given property
 *   replays:    amount of replays to test determinism, setting this to -1
 *               disables determinism test and shrinking.
 *   capacity:   maximum words a tape can record
 *   inprocess:  whether or not to run without forking a child process
 *   timeout:    in seconds, the amount of time to timeout a child if it hangs
 *               during a trial, deferred functions included. Note that using
 *               this in combination with inprocess (no-fork) will interrupt the
 *               entire harness.
 */
#define INVAR_CONFIG_FIELDS(X) \
  X(uint64_t, seed)            \
  X(int, trials)               \
  X(int, replays)              \
  X(size_t, capacity)          \
  X(bool, inprocess)           \
  X(unsigned int, timeout)

struct invar_config {
#define INVAR_X(type, name) type name;
  INVAR_CONFIG_FIELDS(INVAR_X)
#undef INVAR_X
};

/*
 * property components
 */

struct invar_context;

/* Writes notes to shared memory only during the final counterexample replay. */
[[gnu::format(printf, 2, 3)]]
void invar_note(struct invar_context *ctx, const char *fmt, ...);

/* Push callback to LIFO stack to free a generated structure after every trial.
 * NULL for the fn argument defaults to free(ptr) */
void invar_defer(struct invar_context *ctx, void (*fn)(void *), void *ptr);

/* Expect signal `sig` to end the predicate from here on, e.g. SIGABRT for an
 * operation that must panic. The trial passes if it does, and fails if the
 * predicate returns or ends in any other way. Call this right before the
 * operation, so that an earlier signal is still a failure.
 *
 * SIGSEGV is weak evidence that an operation was refused, since it may as well
 * have gone out of bounds. SIGALRM is reserved for timeouts.
 *
 * This requires a child process, so it does not work with inprocess. Note that
 * sanitizers replace some signals with their own report, and that they abort as
 * well when given abort_on_error=1. */
void invar_expect(struct invar_context *ctx, int sig);

/* Allocate zeroed memory that is freed after the trial. */
void *invar_alloc(struct invar_context *ctx, size_t size);

/*
 * property: a predicate that must hold true for all generated inputs.
 */

typedef bool (*invar_predicate_fn)(struct invar_context *ctx);

struct invar_property {
  const char         *name;
  invar_predicate_fn  predicate;
  struct invar_config cfg;
};

/* Define a property. The body receives `ctx` which is an opaque pointer with
 * all of the information the run requires. Return true if the property holds.
 */
#define INVAR_PROPERTY(name) \
  static bool name(struct invar_context *ctx [[maybe_unused]])

/* Fail the property if `expr` is false, and note which expression it was. Can
 * be used in a predicate, or in any function that returns bool and has a `ctx`.
 */
#define INVAR_CHECK(expr)                         \
  do {                                            \
    if (!(expr)) {                                \
      invar_note(ctx, "check failed: %s", #expr); \
      return false;                               \
    }                                             \
  } while (0)

/* Define a property in the property table. Function name is stringized, and
 * config parameter can be passed as variable args. */
#define INVAR_PROP(fn, ...)                              \
  {                                                      \
    .name = #fn, .predicate = fn, .cfg = { __VA_ARGS__ } \
  }

/*
 * generators: data generation and entropy sourcing
 *   We want to design generators to return the simplest structures when given a
 *   0. In other words, if we are making a tree we terminate the branch, or if
 *   we are generating a list, we stop adding elements and place our sentinel
 *   value.
 */

/* Define a generator function. The body receives `ctx` which is an opaque
 * pointer with all of the information the run requires. Optionally, extra
 * arguments can be defined in variable args. */
#define INVAR_GENERATOR(type, name, ...)                              \
  type name(struct invar_context *ctx [[maybe_unused]] __VA_OPT__(, ) \
                __VA_ARGS__)

/* Draw over the range of each type. If a tape is exhausted, drawing returns 0.
 *
 * Draws are not uniform. Wide ranges, including those of invar_draw_range,
 * favor their lowest and highest values. */
uint8_t  invar_draw_u8(struct invar_context *ctx);
uint16_t invar_draw_u16(struct invar_context *ctx);
uint32_t invar_draw_u32(struct invar_context *ctx);
uint64_t invar_draw_u64(struct invar_context *ctx);
bool     invar_draw_bool(struct invar_context *ctx);

int8_t  invar_draw_i8(struct invar_context *ctx);
int16_t invar_draw_i16(struct invar_context *ctx);
int32_t invar_draw_i32(struct invar_context *ctx);
int64_t invar_draw_i64(struct invar_context *ctx);

/* Weighted coin flip, p should be a value between 0-100, aborts otherwise. */
bool invar_draw_bernoulli(struct invar_context *ctx, uint64_t p);

/* Whether to add another element to a structure that holds `i` of them, never
 * exceeding `max`. Lengths are limited to a part of `max` that grows over the
 * first three quarters of the trials, and are equally likely up to there. Since
 * each element comes with a draw of its own, the shrinker can remove any of
 * them.
 *
 *   for (size_t i = 0; invar_draw_more(ctx, i, 100); i++)
 *     push(stack, invar_draw_u8(ctx));
 */
bool invar_draw_more(struct invar_context *ctx, size_t i, size_t max);

/* Draw in [min, max]. Shrinks towards zero, or towards the bound closest to it
 * if zero is not in range. Aborts if min > max. */
int64_t invar_draw_range(struct invar_context *ctx, int64_t min, int64_t max);

/* Draw a finite double in [min, max]. Shrinks towards zero as invar_draw_range
 * does, and prefers whole numbers, then halves, and so on. Aborts if either
 * bound is not finite or if min > max. */
double invar_draw_float(struct invar_context *ctx, double min, double max);

/* Draw an element of an array, which must not be a pointer. Requires a `ctx`.
 */
#define INVAR_PICK(array) \
  ((array)[invar_draw_range(ctx, 0, sizeof(array) / sizeof(*(array)) - 1)])

/*
 * specification: full definition of the properties of an object.
 */
struct invar_specification {
  const char                  *name;
  const struct invar_property *props;
  struct invar_config          cfg;
};

/* Entry point for a specification. Returns 0 if all tests pass, 1 if a property
 * failed or gave up, and exits with error code 2 for usage errors. */
int invar_entry(const struct invar_specification *spec, int argc, char *argv[]);

/* Entry macro for specification verification. */
#define INVAR_VERIFY(spec) \
  int main(int argc, char *argv[]) { return invar_entry(spec, argc, argv); }

#endif
