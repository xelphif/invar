/*
 * patience.c - checks that we stop replaying and shrinking after some time.
 *
 * Copyright (c) 2026 Joshua Quiroz
 * SPDX-License-Identifier: MIT
 */

#define PATIENCE 1

#include "invar.c"
#include "unit.h"

/* Every candidate that still fails takes a tenth of a second. */
INVAR_PROPERTY(fails_slowly) {
  int above = 0;
  for (int i = 0; i < 40; i++)
    above += invar_draw_u8(ctx) > 20;

  if (above > 20) usleep(100000);

  return above <= 20;
}

static struct outcome blame(struct trial *tr) {
  struct outcome o = {.r = complete(run, tr)};

  o.flaky = isflaky(tr, o.r);
  o.rough = !shrink(tr, o.r);

  return o;
}

UNIT_TEST(patience) {
  struct options        o    = {0};
  struct invar_property prop = INVAR_PROP(fails_slowly, .replays = 1000);
  prop.cfg                   = resolve(&prop, (struct invar_config){0}, &o, 1);

  struct shared *shm = shminit(prop.cfg.capacity);
  struct trial   tr  = {.prop = &prop, .shm = shm, .trials = prop.cfg.trials};

  double         start = now();
  struct outcome out   = blame(&tr);
  double         took  = now() - start;

  UNIT_CHECK(out.r.v == FAIL);
  UNIT_CHECK(!out.flaky);
  UNIT_CHECK(out.rough);

  // a second for each phase, plus whatever was running at the time
  UNIT_CHECK(took > 2 * PATIENCE - 0.5 && took < 2 * PATIENCE + 2, "%g", took);

  // what is left is still a failure
  UNIT_CHECK(resulteq(execute(replay, &tr), out.r));

  shmfree(shm, prop.cfg.capacity);

  return true;
}

struct utest tests[] = {
    UNIT(patience),

    {0},
};

UNIT_RUN(tests)
