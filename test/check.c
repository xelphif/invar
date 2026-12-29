/*
 * check.c - runs whole properties through `check` and inspects the report.
 *
 * Copyright (c) 2026 Joshua Quiroz
 * SPDX-License-Identifier: MIT
 */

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
  CHECK_SHOWS(out, "discards: 100");

  return true;
}

UNIT_TEST(check_signal) {
  char out[REPORT_LEN];

  UNIT_CHECK(REPORT(out, aborts) == FAIL);
  CHECK_SHOWS(out, "signal!: Aborted");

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
  CHECK_SHOWS(out, "signal!: Alarm clock");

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
  CHECK_SHOWS(out, "signal!: Alarm clock");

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

struct utest tests[] = {
    UNIT(check_fail),
    UNIT(check_skip),
    UNIT(check_signal),

    UNIT(check_certain),
    UNIT(bernoulli_replay),
    UNIT(check_bad_note),
    UNIT(check_timeout),
    UNIT(check_load_longer),
    UNIT(config_capacity),
    UNIT(check_ignored_signals),
    UNIT(draw_edges),
    {0},
};

UNIT_RUN(tests)
