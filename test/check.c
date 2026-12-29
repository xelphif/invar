/*
 * check.c - runs whole properties through `check` and inspects the report.
 *
 * Copyright (c) 2026 Joshua Quiroz
 * SPDX-License-Identifier: MIT
 */

#include <float.h>
#include <sys/stat.h>

// Shrink to the end no matter how slow the machine is. See patience.c instead.
#define PATIENCE 3600

#include "invar.c"
#include "unit.h"

#define REPORT_LEN 8192

/* Check a property with a fixed seed, and write its report to `out`. */
static enum verdict report(char out[REPORT_LEN], struct invar_property prop,
                           struct options o) {
  prop.cfg = resolve(&prop, (struct invar_config){0}, &o, 1);

  memset(out, 0, REPORT_LEN);
  FILE *stream = fmemopen(out, REPORT_LEN - 1, "w");
  if (!stream) die("could not open report buffer");

  struct printer pr = {.stream = stream, .cmd = "spec", .o = &o};
  enum verdict   v  = check(&o, &prop, &pr);

  fclose(stream);

  return v;
}

#define REPORT(out, fn, ...)                                      \
  report(out, (struct invar_property)INVAR_PROP(fn, __VA_ARGS__), \
         (struct options){0})

#define CHECK_SHOWS(out, str) UNIT_CHECK(strstr(out, str), "report: %s", out)
#define CHECK_HIDES(out, str) UNIT_CHECK(!strstr(out, str), "report: %s", out)

/*
 * verdicts
 */

INVAR_PROPERTY(small) {
  uint8_t a = invar_draw_u8(ctx);

  invar_note(ctx, "a = %d", a);

  return a < 5;
}

INVAR_PROPERTY(draws) {
  for (int i = 0; i < 4; i++)
    invar_draw_u8(ctx);

  return true;
}

INVAR_PROPERTY(aborts) { abort(); }

/* The report of a failure holds the shrunken counterexample. */
UNIT_TEST(check_fail) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, small) == FAIL);
  CHECK_SHOWS(out, "FAIL small");
  CHECK_SHOWS(out, "a = 5\n");
  CHECK_HIDES(out, "flaky");

  return true;
}

UNIT_TEST(check_skip) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, draws, .capacity = 4) == OK);
  UNIT_CHECK(REPORT(out, draws, .capacity = 3) == SKIP);
  CHECK_SHOWS(out, "discards: 1000");

  return true;
}

UNIT_TEST(check_signal) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, aborts) == FAIL);
  CHECK_SHOWS(out, "signal: Aborted");

  return true;
}

/*
 * color
 */

/* Verdicts and names are styled, and nothing else is. */
UNIT_TEST(color_report) {
  char  out[REPORT_LEN] = {0};
  FILE *stream          = fmemopen(out, REPORT_LEN - 1, "w");
  UNIT_CHECK(stream);

  struct options o  = {0};
  struct printer pr = {.stream = stream, .o = &o, .color = true};
  phead(&pr, "spec", 1);
  pstatus(&pr, OK, "a");
  pstatus(&pr, FAIL, "b");
  pfield(&pr, "seed", "%d", 1);
  fclose(stream);

  UNIT_CHECK(!strcmp(out, "Verifying '\033[1mspec\033[0m' "
                          "(seed: 0x0000000000000001)\n"
                          "\033[1;32mOK  \033[0m \033[1ma\033[0m\n"
                          "\033[1;31mFAIL\033[0m \033[1mb\033[0m\n"
                          "     seed: 1\n"),
             "report: %s", out);

  return true;
}

/* We only color a capable terminal, and only if nobody objects. */
UNIT_TEST(color_allowed) {
  FILE *term = fopen("/dev/ptmx", "w"), *file = tmpfile();
  UNIT_CHECK(term && file);

  unsetenv("NO_COLOR");
  setenv("TERM", "xterm", 1);
  UNIT_CHECK(colored(term, false));
  UNIT_CHECK(!colored(term, true));
  UNIT_CHECK(!colored(file, false));

  setenv("NO_COLOR", "1", 1);
  UNIT_CHECK(!colored(term, false));
  setenv("NO_COLOR", "", 1);
  UNIT_CHECK(colored(term, false));

  setenv("TERM", "dumb", 1);
  UNIT_CHECK(!colored(term, false));
  unsetenv("TERM");
  UNIT_CHECK(!colored(term, false));

  fclose(term);
  fclose(file);

  return true;
}

/*
 * regressions
 */

/* Neither flip can go the other way, not even in a shrunken counterexample. */
INVAR_PROPERTY(certain) {
  uint8_t a     = invar_draw_u8(ctx);
  bool    never = invar_draw_bernoulli(ctx, 0);
  bool    sure  = invar_draw_bernoulli(ctx, 100);

  invar_note(ctx, "a = %d, never = %d, sure = %d", a, never, sure);

  return a < 5 && !never && sure;
}

UNIT_TEST(check_certain) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, certain) == FAIL);
  CHECK_SHOWS(out, "a = 5, never = 0, sure = 1");

  return true;
}

UNIT_TEST(bernoulli_replay) {
  uint64_t             w[] = {1, 0};
  struct tape          t   = tinit(2, w);
  struct invar_context c   = {.t = &t};

  t.len = 2;
  trewind(&t);

  UNIT_CHECK(!invar_draw_bernoulli(&c, 0));
  UNIT_CHECK(invar_draw_bernoulli(&c, 100));

  UNIT_CHECK(!invar_draw_bernoulli(&c, 100));
  UNIT_CHECK(t.overrun);

  return true;
}

INVAR_PROPERTY(bad_note) {
  invar_note(ctx, "good");
  invar_note(ctx, "%d then %s", 5, (const char *)8);

  return false;
}

UNIT_TEST(check_bad_note) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, bad_note) == FAIL);
  CHECK_SHOWS(out, "|  good\n");
  CHECK_HIDES(out, "5 then");

  return true;
}

static void spin(void *) {
  for (;;)
    pause();
}

INVAR_PROPERTY(hangs_after) {
  invar_defer(ctx, spin, NULL);

  return true;
}

UNIT_TEST(check_timeout) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, hangs_after, .timeout = 1, .replays = -1) == FAIL);
  CHECK_SHOWS(out, "signal: Alarm clock");

  return true;
}

UNIT_TEST(check_load_longer) {
  char     out[REPORT_LEN];
  uint64_t w[] = {9, 9};

  UNIT_CHECK(report(out, (struct invar_property)INVAR_PROP(small),
                    (struct options){.w = w, .len = 2}) == FAIL);
  CHECK_HIDES(out, "flaky");
  CHECK_SHOWS(out, "a = 5\n");

  return true;
}

UNIT_TEST(config_capacity) {
  struct invar_config c = {.trials = 1, .capacity = 1};
  UNIT_CHECK(cfgvalid(c));

  c.capacity = 0;
  UNIT_CHECK(!cfgvalid(c));

  c.capacity = -1;
  UNIT_CHECK(!cfgvalid(c));

  // the smallest capacity whose words alone wrap around
  c.capacity = SIZE_MAX / sizeof(uint64_t) + 1;
  UNIT_CHECK(!cfgvalid(c));

  return true;
}

INVAR_PROPERTY(hangs) {
  spin(NULL);

  return true;
}

UNIT_TEST(check_ignored_signals) {
  char out[REPORT_LEN];

  signal(SIGCHLD, SIG_IGN);
  signal(SIGALRM, SIG_IGN);

  UNIT_CHECK(REPORT(out, hangs, .timeout = 1, .replays = -1) == FAIL);
  CHECK_SHOWS(out, "signal: Alarm clock");

  return true;
}

/*
 * draws
 */

/* Wide ranges reach both ends often, while narrow ones do not favor them. */
UNIT_TEST(draw_edges) {
  uint64_t             w[1];
  struct tape          t = tinit(1, w);
  struct invar_context c = {.t = &t};

  int wide[2] = {0}, narrow[2] = {0};

  for (int i = 0; i < 16000; i++) {
    tseed(&t, i);
    uint64_t x = invar_draw_u64(&c);
    wide[0] += x == 0;
    wide[1] += x == UINT64_MAX;

    tseed(&t, i);
    int64_t y = invar_draw_range(&c, -8, 7);
    UNIT_CHECK(y >= -8 && y <= 7);
    narrow[0] += y == -8;
    narrow[1] += y == 7;
  }

  // both are expected 1000 times
  for (int i = 0; i < 2; i++) {
    UNIT_CHECK(wide[i] > 850 && wide[i] < 1150, "%d", wide[i]);
    UNIT_CHECK(narrow[i] > 850 && narrow[i] < 1150, "%d", narrow[i]);
  }

  return true;
}

/*
 * expected signals
 */

INVAR_PROPERTY(expected) {
  invar_draw_u8(ctx);

  invar_expect(ctx, SIGABRT);
  abort();
}

/* The abort is missing for a single value, which takes many children to reach.
 */
INVAR_PROPERTY(expected_mostly) {
  uint8_t a = invar_draw_u8(ctx);
  invar_note(ctx, "a = %d", a);

  invar_expect(ctx, SIGABRT);
  if (a != 200) abort();

  return true;
}

INVAR_PROPERTY(expected_late) {
  if (invar_draw_u8(ctx) > 5) abort();

  invar_expect(ctx, SIGABRT);
  abort();
}

INVAR_PROPERTY(expected_other) {
  invar_expect(ctx, SIGABRT);
  raise(SIGTERM);

  return true;
}

UNIT_TEST(expect) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, expected) == OK);
  UNIT_CHECK(REPORT(out, expected, .capacity = 1) == OK);

  UNIT_CHECK(REPORT(out, expected_late) == FAIL);
  CHECK_SHOWS(out, "signal: Aborted");

  UNIT_CHECK(REPORT(out, expected_other) == FAIL);
  CHECK_SHOWS(out, "expected: Aborted\n     signal: Terminated");

  return true;
}

UNIT_TEST(expect_returned) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, expected_mostly, .trials = 5000) == FAIL);
  CHECK_SHOWS(out, "expected: Aborted, but the predicate returned");
  CHECK_SHOWS(out, "a = 200\n");

  return true;
}

INVAR_PROPERTY(expected_overrun) {
  invar_draw_u8(ctx);
  invar_draw_u8(ctx);

  invar_expect(ctx, SIGABRT);
  abort();
}

/* Running out of tape still discards the trial. */
UNIT_TEST(expect_skip) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, expected_overrun, .capacity = 1) == SKIP);
  CHECK_SHOWS(out, "discards: 1000");

  return true;
}

INVAR_PROPERTY(expected_never) {
  invar_expect(ctx, SIGABRT);

  return true;
}

/* Without a child, stderr is ours and must be given back. */
UNIT_TEST(expect_unmute) {
  char        out[REPORT_LEN];
  struct stat a, b;

  fstat(STDERR_FILENO, &a);
  UNIT_CHECK(REPORT(out, expected_never, .inprocess = true) == FAIL);
  fstat(STDERR_FILENO, &b);

  UNIT_CHECK(a.st_dev == b.st_dev && a.st_ino == b.st_ino);

  return true;
}

/*
 * shrinking
 */

/* A list whose length is drawn before its elements. */
static size_t genlist(struct invar_context *ctx, int out[50]) {
  size_t n = invar_draw_range(ctx, 0, 50);

  for (size_t i = 0; i < n; i++) {
    out[i] = invar_draw_u8(ctx);
    invar_note(ctx, "%d", out[i]);
  }

  return n;
}

INVAR_PROPERTY(list_small) {
  int    v[50];
  size_t n = genlist(ctx, v);

  for (size_t i = 0; i < n; i++)
    if (v[i] > 250) return false;

  return true;
}

UNIT_TEST(shrink_length) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, list_small) == FAIL);
  CHECK_SHOWS(out, "iteration 0\n     |  251\n     rerun");

  return true;
}

INVAR_PROPERTY(coins_unique) {
  int v[100], n = 0;

  while (n < 100 && invar_draw_bernoulli(ctx, 95)) {
    v[n] = invar_draw_u8(ctx);
    invar_note(ctx, "%d", v[n]);

    for (int i = 0; i < n; i++)
      if (v[i] > 10 && v[i] == v[n]) return false;

    n++;
  }

  return true;
}

UNIT_TEST(shrink_duplicates) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, coins_unique) == FAIL);
  CHECK_SHOWS(out, "     |  11\n     |  11\n     rerun");

  return true;
}

INVAR_PROPERTY(list_palindrome) {
  int    v[50];
  size_t n = genlist(ctx, v);

  for (size_t i = 0; i < n; i++)
    if (v[i] != v[n - 1 - i]) return false;

  return true;
}

UNIT_TEST(shrink_order) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, list_palindrome) == FAIL);
  CHECK_SHOWS(out, "     |  0\n     |  1\n     rerun");

  return true;
}

/*
 * conveniences
 */

INVAR_PROPERTY(allocates) {
  unsigned char *p = invar_alloc(ctx, 64);
  size_t         i = invar_draw_range(ctx, 0, 63);

  bool zero = p[i] == 0;
  p[i]      = 1;

  return zero;
}

/* Memory is zeroed, and a leak would be an ERR under sanitizers. */
UNIT_TEST(alloc_zeroed) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, allocates) == OK);

  return true;
}

INVAR_PROPERTY(checks) {
  int a = invar_draw_u8(ctx);

  INVAR_CHECK(a >= 0);
  INVAR_CHECK(a % 100 < 50);

  return true;
}

UNIT_TEST(check_expression) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, checks) == FAIL);
  CHECK_SHOWS(out, "check failed: a % 100 < 50\n");
  CHECK_HIDES(out, "a >= 0");

  return true;
}

INVAR_PROPERTY(expected_term) {
  invar_expect(ctx, SIGTERM);
  raise(SIGTERM);

  return true;
}

INVAR_PROPERTY(expected_alarm) {
  invar_expect(ctx, SIGALRM);
  spin(NULL);

  return true;
}

UNIT_TEST(expect_signal) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, expected_term) == OK);

  // refused before it is expected, so it fails right away
  UNIT_CHECK(REPORT(out, expected_alarm) == FAIL);
  CHECK_SHOWS(out, "signal: Aborted");
  CHECK_HIDES(out, "expected!");

  return true;
}

/* Negative integers stop at the exact limit, as positive ones do. */
INVAR_PROPERTY(above_minus_five) {
  int64_t a = invar_draw_range(ctx, -1000, 1000);
  invar_note(ctx, "a = %" PRId64, a);

  return a >= -5;
}

INVAR_PROPERTY(near_zero) {
  int64_t a = invar_draw_range(ctx, -1000, 1000);
  invar_note(ctx, "a = %" PRId64, a);

  return a >= -5 && a <= 5;
}

INVAR_PROPERTY(all_negative) {
  int64_t a = invar_draw_range(ctx, -90, -10);
  invar_note(ctx, "a = %" PRId64, a);

  return a >= -20;
}

UNIT_TEST(range_shrinks_to_zero) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, above_minus_five) == FAIL);
  CHECK_SHOWS(out, "a = -6\n");

  UNIT_CHECK(REPORT(out, near_zero) == FAIL);
  CHECK_SHOWS(out, "a = 6\n");

  UNIT_CHECK(REPORT(out, all_negative) == FAIL);
  CHECK_SHOWS(out, "a = -21\n");

  return true;
}

/* Every word maps to its own integer, without leaving the range. */
UNIT_TEST(range_words) {
  uint64_t             w[1];
  struct tape          t = tinit(1, w);
  struct invar_context c = {.t = &t};

  const int64_t ranges[][2] = {
      {0,   9 },
      {3,   9 },
      {-9,  0 },
      {-9,  -3},
      {-1,  9 },
      {-9,  1 },
      {-4,  4 },
      {5,   5 },
      {-5,  -5},
      {-10, 2 },
      {0,   0 }
  };

  for (size_t i = 0; i < sizeof(ranges) / sizeof(*ranges); i++) {
    int64_t min = ranges[i][0], max = ranges[i][1];
    bool    seen[32] = {0};

    for (int64_t j = 0; j <= max - min; j++) {
      uint64_t word = j;
      tload(&t, &word, 1);

      int64_t x = invar_draw_range(&c, min, max);
      UNIT_CHECK(x >= min && x <= max);
      UNIT_CHECK(!seen[x - min]);
      seen[x - min] = true;
    }
  }

  uint64_t last = UINT64_MAX;
  tload(&t, &last, 1);
  UNIT_CHECK(invar_draw_range(&c, INT64_MIN, INT64_MAX) == INT64_MIN);

  return true;
}

/* Full ranges reach their limits, where negating or adding overflows. */
UNIT_TEST(draw_signed_edges) {
  uint64_t             w[1];
  struct tape          t = tinit(1, w);
  struct invar_context c = {.t = &t};

  int min = 0, max = 0, zero = 0, negative = 0;

  for (int i = 0; i < 16000; i++) {
    tseed(&t, i);
    int64_t x = invar_draw_i64(&c);

    min += x == INT64_MIN;
    max += x == INT64_MAX;
    zero += x == 0;
    negative += x < 0;

    tseed(&t, i);
    invar_draw_i8(&c);
    UNIT_CHECK(t.w[0] <= UINT8_MAX);
  }

  UNIT_CHECK(min > 850 && min < 1150, "%d", min);
  UNIT_CHECK(max > 850 && max < 1150, "%d", max);
  UNIT_CHECK(zero > 850 && zero < 1150, "%d", zero);
  UNIT_CHECK(negative > 7000 && negative < 9000, "%d", negative);

  return true;
}

/*
 * floats
 */

INVAR_PROPERTY(float_above) {
  double x = invar_draw_float(ctx, -100, 100);
  invar_note(ctx, "x = %g", x);

  return x <= 2.3;
}

INVAR_PROPERTY(float_whole) {
  double x = invar_draw_float(ctx, -100, 100);
  invar_note(ctx, "x = %g", x);

  return x == (int)x;
}

/* Only fails when a sum is rounded, which takes every digit of a double. */
INVAR_PROPERTY(float_associative) {
  double a = invar_draw_float(ctx, 0, 1);
  double b = invar_draw_float(ctx, 0, 1);
  double c = invar_draw_float(ctx, 0, 1);

  return (a + b) + c == a + (b + c);
}

UNIT_TEST(float_shrinks) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, float_above) == FAIL);
  CHECK_SHOWS(out, "x = 3\n");

  UNIT_CHECK(REPORT(out, float_whole) == FAIL);
  CHECK_SHOWS(out, "x = 0.5\n");

  UNIT_CHECK(REPORT(out, float_associative, .trials = 5000) == FAIL);

  return true;
}

/* Stays in range no matter how wide, narrow, or far from zero it is. */
UNIT_TEST(float_bounds) {
  uint64_t             w[2];
  struct tape          t = tinit(2, w);
  struct invar_context c = {.t = &t};

  const double ranges[][2] = {
      {0,        1       },
      {-1,       1       },
      {0.1,      0.2     },
      {-0.2,     -0.1    },
      {-1e300,   1e300   },
      {1e-300,   2e-300  },
      {1e15,     1e15 + 1},
      {5,        5       },
      {-DBL_MAX, DBL_MAX },
      {0,        5e-324  }
  };

  for (size_t i = 0; i < sizeof(ranges) / sizeof(*ranges); i++) {
    double min = ranges[i][0], max = ranges[i][1], first = 0;
    bool   varies = false;

    for (int j = 0; j < 2000; j++) {
      tseed(&t, mix(i, j));

      double x = invar_draw_float(&c, min, max);
      UNIT_CHECK(x >= min && x <= max, "%g not in [%g, %g]", x, min, max);

      if (j == 0) first = x;
      varies |= x != first;
    }

    UNIT_CHECK(varies == (min != max), "[%g, %g]", min, max);
  }

  return true;
}

static size_t draw_length(struct invar_context *ctx, size_t max) {
  size_t n = 0;
  while (invar_draw_more(ctx, n, max))
    n++;

  return n;
}

UNIT_TEST(more_uniform) {
  uint64_t             w[16];
  struct tape          t = tinit(16, w);
  struct invar_context c = {.t = &t};

  int lengths[11] = {0};

  for (int i = 0; i < 11000; i++) {
    tseed(&t, i);
    size_t n = draw_length(&c, 10);
    UNIT_CHECK(n <= 10);
    lengths[n]++;
  }

  for (int n = 0; n <= 10; n++)
    UNIT_CHECK(lengths[n] > 850 && lengths[n] < 1150, "%d", lengths[n]);

  // a loaded tape can not exceed the maximum either
  const uint64_t ones[] = {1, 1, 1, 1};
  tload(&t, ones, 4);
  UNIT_CHECK(draw_length(&c, 3) == 3);
  UNIT_CHECK(!t.overrun);

  UNIT_CHECK(draw_length(&c, 0) == 0);

  return true;
}

/* An element in the middle can be removed, unlike with a length drawn first. */
INVAR_PROPERTY(more_middle) {
  int first = 0, last = 0;

  for (size_t i = 0; invar_draw_more(ctx, i, 50); i++) {
    last = invar_draw_u8(ctx);
    if (i == 0) first = last;
    invar_note(ctx, "%d", last);
  }

  return first <= 100 || last <= 200 || first == last;
}

UNIT_TEST(more_shrinks) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, more_middle) == FAIL);
  CHECK_SHOWS(out, "     |  101\n     |  201\n     rerun");

  return true;
}

UNIT_TEST(more_grows) {
  uint64_t             w[128];
  struct tape          t = tinit(128, w);
  struct invar_context c = {.t = &t};

  size_t longest[4] = {0};

  for (int i = 0; i < 1000; i++) {
    tseed(&t, i);
    tgrow(&t, i, 1000);

    size_t n = draw_length(&c, 100);
    if (n > longest[i / 250]) longest[i / 250] = n;
  }

  UNIT_CHECK(longest[0] > 25 && longest[0] <= 34, "%zu", longest[0]);
  UNIT_CHECK(longest[1] > 55 && longest[1] <= 67, "%zu", longest[1]);
  UNIT_CHECK(longest[2] > 88, "%zu", longest[2]);
  UNIT_CHECK(longest[3] == 100, "%zu", longest[3]);

  return true;
}

/* Neither the size nor the limit can overflow, and one element always fits. */
UNIT_TEST(more_limits) {
  struct tape t = tinit(0, NULL);

  UNIT_CHECK(limit(&t, 7) == 7);

  tgrow(&t, 0, 1000);
  UNIT_CHECK(limit(&t, 0) == 0);
  UNIT_CHECK(limit(&t, 5) == 1);
  UNIT_CHECK(limit(&t, 7500) == 10);

  tgrow(&t, 374, 1000);
  UNIT_CHECK(limit(&t, 1000) == 500);
  UNIT_CHECK(limit(&t, UINT64_MAX) == UINT64_MAX / 2);

  tgrow(&t, UINT64_MAX, 1000);
  UNIT_CHECK(limit(&t, UINT64_MAX) == UINT64_MAX);

  for (int trials = 1; trials < 9; trials++) {
    tgrow(&t, trials - 1, trials);
    UNIT_CHECK(limit(&t, 100) == 100, "%d", trials);
  }

  return true;
}

static bool op_one(struct invar_context *) { return true; }
static bool op_two(struct invar_context *) { return false; }

static bool (*const ops[])(struct invar_context *) = {op_one, op_two};

/* Picks every element, including one that is a function to call. */
INVAR_PROPERTY(picks) {
  static const int primes[] = {2, 3, 5, 7};

  int p = INVAR_PICK(primes);
  invar_note(ctx, "p = %d", p);

  INVAR_CHECK(p == 2 || p == 3 || p == 5 || p == 7);

  return p != 7 || INVAR_PICK(ops)(ctx);
}

UNIT_TEST(pick_element) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, picks) == FAIL);
  CHECK_SHOWS(out, "p = 7\n     rerun");

  return true;
}

/* Notes are only given out for the final replay, which must not be muted. */
INVAR_PROPERTY(complains) {
  fputs("complaint\n", stderr);

  return invar_draw_u8(ctx) < 5;
}

UNIT_TEST(replays_quiet) {
  char out[REPORT_LEN], buf[4096] = "";

  FILE *f = tmpfile();
  if (!f) return false;

  int saved = dup(STDERR_FILENO);
  dup2(fileno(f), STDERR_FILENO);
  enum verdict v = REPORT(out, complains);
  unmute(saved);

  rewind(f);
  buf[fread(buf, 1, sizeof(buf) - 1, f)] = '\0';
  fclose(f);

  int count = 0;
  for (const char *p = buf; (p = strstr(p, "complaint")); p++)
    count++;

  // once per trial of the first run, and once for the counterexample
  UNIT_CHECK(v == FAIL);
  const char *iter = strstr(out, "iteration ");
  UNIT_CHECK(iter);
  UNIT_CHECK(count == atoi(iter + strlen("iteration ")) + 2, "%d", count);

  return true;
}

/* Makes the child exit as if a sanitizer had found a leak. */
static bool leaked;

static void exit_leaked(void) {
  if (leaked) _exit(23);
}

static void leak(void) {
  if (!leaked) atexit(exit_leaked);
  leaked = true;
}

INVAR_PROPERTY(leaks_rarely) {
  for (size_t i = 0; invar_draw_more(ctx, i, 20); i++) {
    int a = invar_draw_u8(ctx);
    invar_note(ctx, "%d", a);

    if (a == 200) leak();
  }

  return true;
}

INVAR_PROPERTY(leaks_and_fails) {
  int a = invar_draw_u8(ctx);
  invar_note(ctx, "%d", a);

  if (a >= 200) leak();

  return a < 200;
}

UNIT_TEST(err_pinpoint) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, leaks_rarely) == ERR);
  CHECK_SHOWS(out, "iteration ");
  CHECK_SHOWS(out, "     |  200\n     rerun: spec leaks_rarely -s 0x");

  UNIT_CHECK(REPORT(out, leaks_and_fails) == ERR);
  CHECK_SHOWS(out, "     |  200\n     rerun");

  return true;
}

/* Every trial is innocent on its own. */
INVAR_PROPERTY(leaks_together) {
  static int calls;
  if (++calls == 50) leak();

  return true;
}

UNIT_TEST(err_together) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, leaks_together) == ERR);
  CHECK_HIDES(out, "iteration");
  CHECK_HIDES(out, "rerun");

  return true;
}

/* The trial to blame may be among others that end in an expected signal. */
INVAR_PROPERTY(leaks_or_aborts) {
  int a = invar_draw_u8(ctx);
  invar_note(ctx, "%d", a);

  if (a == 7) {
    invar_expect(ctx, SIGABRT);
    abort();
  }

  if (a > 220) leak();

  return true;
}

UNIT_TEST(err_among_signals) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, leaks_or_aborts) == ERR);
  CHECK_SHOWS(out, "     |  221\n     rerun");

  return true;
}

static void abort_anyway(void *) { abort(); }

/* The operation did nothing, and it is only the cleanup that aborts. */
INVAR_PROPERTY(expected_too_late) {
  invar_defer(ctx, abort_anyway, NULL);
  invar_expect(ctx, SIGABRT);

  return true;
}

UNIT_TEST(expect_cleanup) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, expected_too_late) == FAIL);
  CHECK_SHOWS(out, "expected: Aborted, but the predicate returned\n"
                   "     signal: Aborted");

  return true;
}

/*
 * odds and ends
 */

INVAR_PROPERTY(talkative) {
  for (int i = 0; i < 1000; i++)
    invar_note(ctx, "line %d", i);

  return false;
}

/* Lines that do not fit are left out as a whole. */
UNIT_TEST(notes_truncated) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, talkative) == FAIL);
  CHECK_SHOWS(out, "     |  line 0\n");
  CHECK_SHOWS(out, "     |  ...\n     rerun");
  CHECK_HIDES(out, "line 999");

  const char *last = strstr(out, "     |  ...");
  UNIT_CHECK(last[-1] == '\n');

  return true;
}

/* A line that fits exactly is kept, and one that is a byte longer is not. */
UNIT_TEST(notes_limit) {
  struct notes         n;
  struct invar_context c = {.n = &n};

  nclear(&n);
  invar_note(&c, "%*s", NOTES_LEN - 1, "");
  UNIT_CHECK(!n.truncated);
  UNIT_CHECK(n.len == NOTES_LEN);
  UNIT_CHECK(n.buf[n.len - 1] == '\n');

  nclear(&n);
  invar_note(&c, "%*s", NOTES_LEN, "");
  UNIT_CHECK(n.truncated);
  UNIT_CHECK(n.len == 0);

  return true;
}

INVAR_PROPERTY(notes_char) {
  invar_note(ctx, "c = '%c'", invar_draw_u8(ctx));
  invar_note(ctx, "after");

  return false;
}

/* A character often shrinks to NUL, which must not end the report. */
UNIT_TEST(notes_nul) {
  char       out[REPORT_LEN];
  const char want[] = "     |  c = '\0'\n     |  after\n     rerun";

  UNIT_CHECK(REPORT(out, notes_char) == FAIL);

  const char *notes = strstr(out, "     |  c");
  UNIT_CHECK(notes && !memcmp(notes, want, sizeof(want) - 1));

  return true;
}

UNIT_TEST(check_load_exhausted) {
  char     out[REPORT_LEN];
  uint64_t w[] = {9, 9};

  UNIT_CHECK(report(out, (struct invar_property)INVAR_PROP(draws),
                    (struct options){.w = w, .len = 2}) == SKIP);
  CHECK_SHOWS(out, "tape: loaded, exhausted at word 2");

  return true;
}

/* The command line outranks the table, which outranks the specification. */
UNIT_TEST(config_precedence) {
  struct invar_config   spec = {.trials = 5, .timeout = 6, .seed = 7};
  struct invar_property a    = INVAR_PROP(small, .trials = 8);
  struct invar_property b    = INVAR_PROP(small, .seed = 9);
  struct options        o    = {.env = {.replays = 3}};

  struct invar_config c = resolve(&a, spec, &o, 100);
  UNIT_CHECK(c.trials == 8);
  UNIT_CHECK(c.timeout == 6);
  UNIT_CHECK(c.replays == 3);
  UNIT_CHECK(c.capacity == TAPE_DEFAULT_CAP);
  UNIT_CHECK(c.seed == (100 ^ hash("small")));

  UNIT_CHECK(resolve(&b, spec, &o, 100).seed == 9);

  // -s only outranks a pinned seed if it was meant for this property
  o.env.seed = 11;
  UNIT_CHECK(resolve(&b, spec, &o, 11).seed == 9);
  o.single = true;
  UNIT_CHECK(resolve(&b, spec, &o, 11).seed == 11);

  return true;
}

/* Misuse of the interface is an abort, which a property reports as such. */
INVAR_PROPERTY(bad_range) {
  invar_draw_range(ctx, 1, 0);
  return true;
}

INVAR_PROPERTY(bad_float) {
  invar_draw_float(ctx, 0, INFINITY);
  return true;
}

INVAR_PROPERTY(bad_coin) {
  invar_draw_bernoulli(ctx, 101);
  return true;
}

UNIT_TEST(misuse_aborts) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, bad_range) == FAIL);
  CHECK_SHOWS(out, "signal: Aborted");
  UNIT_CHECK(REPORT(out, bad_float) == FAIL);
  CHECK_SHOWS(out, "signal: Aborted");
  UNIT_CHECK(REPORT(out, bad_coin) == FAIL);
  CHECK_SHOWS(out, "signal: Aborted");

  return true;
}

/* Words are clamped to the type that they are drawn as. */
UNIT_TEST(draw_types) {
  uint64_t             w[1], big = UINT64_MAX;
  struct tape          t = tinit(1, w);
  struct invar_context c = {.t = &t};

#define LAST(draw) (tload(&t, &big, 1), draw(&c))
  UNIT_CHECK(LAST(invar_draw_u8) == UINT8_MAX);
  UNIT_CHECK(LAST(invar_draw_u16) == UINT16_MAX);
  UNIT_CHECK(LAST(invar_draw_u32) == UINT32_MAX);
  UNIT_CHECK(LAST(invar_draw_u64) == UINT64_MAX);
  UNIT_CHECK(LAST(invar_draw_i8) == INT8_MIN);
  UNIT_CHECK(LAST(invar_draw_i16) == INT16_MIN);
  UNIT_CHECK(LAST(invar_draw_i32) == INT32_MIN);
  UNIT_CHECK(LAST(invar_draw_i64) == INT64_MIN);
#undef LAST

  return true;
}

/* Encoding and decoding are inverses, and malformed input is refused. */
UNIT_TEST(base64_round_trip) {
  uint64_t in[7] = {0}, out[8];
  char     str[128];
  size_t   len;

  for (size_t n = 0; n <= 7; n++) {
    for (size_t i = 0; i < n; i++)
      in[i] = mix(n, i);

    UNIT_CHECK(b64enc(str, in, n) == b64size(n));
    UNIT_CHECK(b64words(strlen(str)) >= n);
    UNIT_CHECK(b64dec(str, strlen(str), out, &len));
    UNIT_CHECK(len == n);
    UNIT_CHECK(!memcmp(in, out, n * sizeof(uint64_t)));
  }

  UNIT_CHECK(b64dec("+/+/+/+/+/8=", 12, out, &len) && len == 1);
  UNIT_CHECK(!b64dec("AAAAAAAAAAA", 11, out, &len));
  UNIT_CHECK(!b64dec("AAAAAAAAAA==", 12, out, &len));
  UNIT_CHECK(!b64dec("AAAA*AAAAAA=", 12, out, &len));
  UNIT_CHECK(!b64dec("AAA=AAAAAAA=", 12, out, &len));

  return true;
}

/* Every trial runs exactly once, and discarded ones do not count. */
INVAR_PROPERTY(skips_half) {
  if (invar_draw_bool(ctx))
    for (int i = 0; i < 8; i++)
      invar_draw_u8(ctx);

  return true;
}

UNIT_TEST(run_counts) {
  struct options        o    = {0};
  struct invar_property prop = INVAR_PROP(skips_half, .capacity = 4);
  prop.cfg                   = resolve(&prop, (struct invar_config){0}, &o, 1);

  struct shared *shm = shminit(prop.cfg.capacity);
  struct trial   tr  = {.prop = &prop, .shm = shm, .trials = 100};

  UNIT_CHECK(complete(run, &tr).v == OK);
  UNIT_CHECK(shm->p.passed == 100);
  UNIT_CHECK(shm->p.skipped > 50 && shm->p.skipped < 200);
  UNIT_CHECK(shm->p.iter == (uint64_t)(100 + shm->p.skipped));

  shmfree(shm, prop.cfg.capacity);

  return true;
}

UNIT_TEST(bernoulli_probability) {
  uint64_t             w[1];
  struct tape          t = tinit(1, w);
  struct invar_context c = {.t = &t};

  for (int p = 0; p <= 100; p += 25) {
    int heads = 0;

    for (int i = 0; i < 100000; i++) {
      tseed(&t, i);
      heads += invar_draw_bernoulli(&c, p);
    }

    UNIT_CHECK(abs(heads - p * 1000) < 500, "%d%%: %d", p, heads);
  }

  return true;
}

/* A signal that a discarded trial expected does not carry over to the next. */
INVAR_PROPERTY(expects_then_skips) {
  if (invar_draw_bool(ctx)) {
    invar_expect(ctx, SIGABRT);
    for (int i = 0; i < 8; i++)
      invar_draw_u8(ctx);
    return true;
  }

  if (invar_draw_u8(ctx) > 250) abort();

  return true;
}

UNIT_TEST(expect_carry) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, expects_then_skips, .capacity = 4) == FAIL);
  CHECK_SHOWS(out, "signal: Aborted");
  CHECK_HIDES(out, "expected!");

  return true;
}

/* Few enough trials leak that only a proper search can find one of them. */
INVAR_PROPERTY(leaks_seldom) {
  int a = invar_draw_u8(ctx), b = invar_draw_range(ctx, 0, 3);
  invar_note(ctx, "%d, %d", a, b);

  if (a == 200 && b == 3) leak();

  return true;
}

UNIT_TEST(err_seldom) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, leaks_seldom, .trials = 5000) == ERR);
  CHECK_SHOWS(out, "     |  200, 3\n     rerun");

  return true;
}

UNIT_TEST(parse_options) {
  char *argv[] = {"spec", "-t",  "12",   "--replays", "3",
                  "-s",   "a:7", "name", NULL};

  optind           = 0; // starts over in glibc
  struct options o = parse(8, argv);

  UNIT_CHECK(o.env.trials == 12);
  UNIT_CHECK(o.env.replays == 3);
  UNIT_CHECK(o.env.seed == 10);
  UNIT_CHECK(o.once && o.first == 7);
  UNIT_CHECK(o.single && !o.dump && !o.w);
  UNIT_CHECK(!strcmp(o.patterns[0], "name") && !o.patterns[1]);

  return true;
}

UNIT_TEST(validate_count) {
  const struct invar_property one[] = {INVAR_PROP(small), {0}};
  const struct invar_property two[] = {
      INVAR_PROP(small), INVAR_PROP(draws), {0}};

  UNIT_CHECK(
      validate(&(struct invar_specification){.name = "a", .props = one}) == 1);
  UNIT_CHECK(
      validate(&(struct invar_specification){.name = "a", .props = two}) == 2);

  return true;
}

/* No word can be lowered alone, as the sum over all of them must not change. */
INVAR_PROPERTY(balanced) {
  int v[6], sum = 0;

  for (int i = 0; i < 6; i++) {
    v[i] = invar_draw_range(ctx, 0, 3);
    sum ^= v[i];
    invar_note(ctx, "%d", v[i]);
  }

  return sum != 0 || invar_draw_u8(ctx) < 9;
}

UNIT_TEST(shrink_zeroes) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, balanced) == FAIL);
  CHECK_SHOWS(out, "     |  0\n     |  0\n     |  0\n"
                   "     |  0\n     |  0\n     |  0\n");

  return true;
}

/* The reported iteration has to cause the error by itself. */
UNIT_TEST(err_iteration) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, leaks_seldom, .trials = 5000) == ERR);

  const char *iter = strstr(out, "iteration ");
  UNIT_CHECK(iter);

  struct options        o    = {.once = true,
                                .first = strtoull(iter + strlen("iteration "), NULL, 10)};
  struct invar_property prop = INVAR_PROP(leaks_seldom, .trials = 5000);

  UNIT_CHECK(report(out, prop, o) == ERR);
  CHECK_SHOWS(out, "     |  200, 3\n");

  return true;
}

/* Notes stay within their buffer, no matter how much of it is in use. */
UNIT_TEST(notes_bounds) {
  struct {
    struct notes n;
    char         guard[2 * NOTES_LEN];
  } s;
  struct invar_context c = {.n = &s.n};

  memset(&s, 'x', sizeof(s));
  nclear(&s.n);

  invar_note(&c, "%*s", NOTES_LEN / 2, "");
  invar_note(&c, "%*s", NOTES_LEN, "");

  UNIT_CHECK(s.n.truncated);
  UNIT_CHECK(s.n.len == NOTES_LEN / 2 + 1);
  for (size_t i = 0; i < sizeof(s.guard); i++)
    UNIT_CHECK(s.guard[i] == 'x');

  return true;
}

/* No alarm is left behind to interrupt whatever comes after a trial. */
UNIT_TEST(alarm_cleared) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, draws, .timeout = 100, .inprocess = true) == OK);
  UNIT_CHECK(alarm(0) == 0);

  return true;
}

/* A word of zero is the integer in range that is closest to zero. */
UNIT_TEST(range_origin) {
  uint64_t             w[1], zero = 0;
  struct tape          t = tinit(1, w);
  struct invar_context c = {.t = &t};

  for (int64_t min = -3; min <= 3; min++)
    for (int64_t max = min; max <= 3; max++) {
      int64_t origin = min > 0 ? min : max < 0 ? max : 0;

      tload(&t, &zero, 1);
      UNIT_CHECK(invar_draw_range(&c, min, max) == origin);
    }

  return true;
}

struct utest tests[] = {
    UNIT(check_fail),
    UNIT(check_skip),
    UNIT(check_signal),
    UNIT(color_report),
    UNIT(color_allowed),

    UNIT(check_certain),
    UNIT(bernoulli_replay),
    UNIT(check_bad_note),
    UNIT(check_timeout),
    UNIT(check_load_longer),
    UNIT(config_capacity),
    UNIT(check_ignored_signals),
    UNIT(draw_edges),
    UNIT(expect),
    UNIT(expect_returned),
    UNIT(expect_skip),
    UNIT(expect_unmute),
    UNIT(shrink_length),
    UNIT(shrink_duplicates),
    UNIT(shrink_order),
    UNIT(alloc_zeroed),
    UNIT(check_expression),
    UNIT(expect_signal),
    UNIT(range_shrinks_to_zero),
    UNIT(range_words),
    UNIT(draw_signed_edges),
    UNIT(float_shrinks),
    UNIT(float_bounds),
    UNIT(more_uniform),
    UNIT(more_shrinks),
    UNIT(more_grows),
    UNIT(more_limits),
    UNIT(pick_element),
    UNIT(replays_quiet),
    UNIT(err_pinpoint),
    UNIT(err_together),
    UNIT(err_among_signals),
    UNIT(expect_cleanup),
    UNIT(notes_truncated),
    UNIT(notes_limit),
    UNIT(notes_nul),
    UNIT(check_load_exhausted),
    UNIT(config_precedence),
    UNIT(misuse_aborts),
    UNIT(draw_types),
    UNIT(base64_round_trip),
    UNIT(run_counts),
    UNIT(bernoulli_probability),
    UNIT(expect_carry),
    UNIT(err_seldom),
    UNIT(parse_options),
    UNIT(validate_count),
    UNIT(shrink_zeroes),
    UNIT(err_iteration),
    UNIT(notes_bounds),
    UNIT(alarm_cleared),
    UNIT(range_origin),
    {0},
};

UNIT_RUN(tests)
