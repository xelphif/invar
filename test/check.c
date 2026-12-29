/*
 * check.c - runs whole properties through `check` and inspects the report.
 *
 * Copyright (c) 2026 Joshua Quiroz
 * SPDX-License-Identifier: MIT
 */

#include <signal.h>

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

struct utest tests[] = {
    UNIT(check_fail),
    UNIT(check_skip),
    UNIT(check_signal),

    {0},
};

UNIT_RUN(tests)
