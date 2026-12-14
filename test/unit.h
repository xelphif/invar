/*
 * unit.h - internal minimal unit test harness
 */

#ifndef UNIT_H
#define UNIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

typedef bool (*unit_fn)(void *);

struct utest {
  unit_fn run;
  void *(*setup)(void *);
  void (*teardown)(void *);
  void *arg;
};

#define UNIT_FN(fn, ...) unit_##fn __VA_OPT__((__VA_ARGS__))
#define UNIT_TEST(fn)    static bool UNIT_FN(fn)(void *ctx [[maybe_unused]])
#define UNIT(fn, ...)    {.run = UNIT_FN(fn) __VA_OPT__(, ) __VA_ARGS__}

#define UNIT_PREDICATE(fn, ...) static bool UNIT_FN(fn)(__VA_ARGS__)

#define UNIT_FIXTURE_SETUP(fn)    unit_##fn##_setup
#define UNIT_FIXTURE_TEARDOWN(fn) unit_##fn##_teardown

#define UNIT_FIXTURE(fn, ...)                                     \
  .setup    = UNIT_FIXTURE_SETUP(fn##__VA_OPT__(_)##__VA_ARGS__), \
  .teardown = UNIT_FIXTURE_TEARDOWN(fn)

#define UNIT_FIXTURE_V(fn, ...)                                   \
  .setup    = UNIT_FIXTURE_SETUP(fn##__VA_OPT__(_)##__VA_ARGS__), \
  .teardown = UNIT_FIXTURE_TEARDOWN(fn##__VA_OPT__(_)##__VA_ARGS__)

#define UNIT_FN_SETUP(fn, ...)    unit_##fn##_setup __VA_OPT__((__VA_ARGS__))
#define UNIT_FN_TEARDOWN(fn, ...) unit_##fn##_teardown __VA_OPT__((__VA_ARGS__))

#define UNIT_SETUP(fn) \
  static void *UNIT_FIXTURE_SETUP(fn)(void *arg [[maybe_unused]])
#define UNIT_TEARDOWN(fn) \
  static void UNIT_FIXTURE_TEARDOWN(fn)(void *ctx [[maybe_unused]])

#define UNIT_ARGP(type, base) (arg ? *((type *)arg) : base)
#define UNIT_ARG(type, val) \
  .arg = &(type) { val }

#define UNIT_CHECK(expr, ...)                                               \
  do {                                                                      \
    if (!(expr)) {                                                          \
      fprintf(stderr, "%s:%d: FAIL %s => %s", __FILE__, __LINE__, __func__, \
              #expr);                                                       \
      if (unit_note[0] != '\0') fprintf(stderr, " | note: %s", unit_note);  \
      __VA_OPT__(fprintf(stderr, " | " __VA_ARGS__);)                       \
      fprintf(stderr, "\n");                                                \
      return false;                                                         \
    }                                                                       \
  } while (0)

#define UNIT_NOTE_LEN 128

#define UNIT_NOTE(fmt, ...) \
  (snprintf(unit_note, UNIT_NOTE_LEN, fmt __VA_OPT__(, ) __VA_ARGS__))

static char unit_note[UNIT_NOTE_LEN];

[[maybe_unused]]
static int unit_run(const char *filename, const struct utest *tests) {
  size_t ac[2] = {0};
  for (const struct utest *u = tests; u->run; u++) {
    unit_note[0] = '\0';

    void *ctx = u->setup ? u->setup(u->arg) : NULL;
    ac[u->run(ctx)]++;
    if (u->teardown) u->teardown(ctx);
  }

  printf("%s: %zu out of %zu passed\n", filename, ac[true],
         ac[true] + ac[false]);

  return ac[false] != 0;
}

#define UNIT_RUN(tests) \
  int main() { return unit_run(__FILE__, tests); }

#endif
