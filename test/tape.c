#include "invar.c"
#include "unit.h"

#define UNIT_TAPE_CAP 4

static const uint64_t vals[] = {1, 2, 4};
static const size_t   vsize  = sizeof(vals) / sizeof(vals[0]);

static void tape_load_array(struct tape *t, const uint64_t *A, size_t n) {
  tseed(t, 0);
  for (size_t i = 0; i < n; i++)
    tchoose(t, A[i], UINT64_MAX);
}

UNIT_SETUP(tape) {
  size_t size = UNIT_ARGP(size_t, UNIT_TAPE_CAP);

  struct tape *t = malloc(tsize(size));

  if (!t) return NULL;

  tinit(t, size);

  return t;
}

UNIT_SETUP(tape_replay) {
  struct tape *t = UNIT_FN_SETUP(tape, arg);

  tape_load_array(t, vals, vsize);

  trewind(t);

  return t;
}

UNIT_SETUP(tape_full) {
  struct tape *t = UNIT_FN_SETUP(tape, arg);

  for (size_t i = 0; i < t->cap; i++)
    tchoose(t, i, UINT16_MAX);

  return t;
}

UNIT_SETUP(tape_overrun) {
  struct tape *t = UNIT_FN_SETUP(tape, arg);

  for (size_t i = 0; i < t->cap + 1; i++)
    tchoose(t, i, UINT16_MAX);

  return t;
}

struct t2 {
  struct tape *a;
  struct tape *b;
};

UNIT_SETUP(tape_t2) {
  struct t2 *tapes = malloc(sizeof(struct t2));

  if (!tapes) return NULL;

  tapes->a = UNIT_FN_SETUP(tape, arg);
  tapes->b = UNIT_FN_SETUP(tape, NULL);

  return tapes;
}

UNIT_TEARDOWN(tape) { free(ctx); }

UNIT_TEARDOWN(tape_t2) {
  struct t2 *tapes = ctx;

  free(tapes->a);
  free(tapes->b);
  free(tapes);
}

/* Invariants that must hold after every operation. */
UNIT_PREDICATE(tape_ok, const struct tape *t) {
  // off <= len <= cap
  UNIT_CHECK(t->off <= t->len);
  UNIT_CHECK(t->len <= t->cap);

  if (!t->replay) UNIT_CHECK(t->off == t->len);
  if (t->overrun) UNIT_CHECK(t->off == t->len);

  return true;
}

/*
 * Ensure that drawing from the tape preserves our values and their order, as
 * well as properly incrementing our offset/length counters and respecting the
 * overflow flag.
 */
UNIT_TEST(tape_draw) {
  struct tape *t = ctx;

  UNIT_CHECK(UNIT_FN(tape_ok, t));

  /* Verify our invariants hold after inserting words to the tape */
  for (size_t i = 0; i < vsize; i++)
    UNIT_CHECK(tchoose(t, vals[i], UINT16_MAX) == vals[i]);

  UNIT_CHECK(t->off == vsize);
  UNIT_CHECK(t->len == vsize);

  for (size_t i = 0; i < vsize; i++)
    UNIT_CHECK(t->w[i] == vals[i]);

  UNIT_CHECK(!t->overrun);

  UNIT_CHECK(UNIT_FN(tape_ok, t));

  return true;
}

/*
 * Ensure that overrun flag is properly set and off <= len <= cap. Ensure that
 * drawing past our tape's limits returns 0.
 */
UNIT_TEST(tape_overrun) {
  struct tape *t = ctx;

  UNIT_NOTE("cap = %zu", t->cap);

  UNIT_CHECK(!t->overrun);
  UNIT_CHECK(t->len == t->cap);

  for (int i = 0; i < 2; i++) {
    UNIT_CHECK(tchoose(t, 7, UINT16_MAX) == 0);
    UNIT_CHECK(t->overrun);
    UNIT_CHECK(t->off == t->cap);
    UNIT_CHECK(t->len == t->cap);
  }

  UNIT_CHECK(UNIT_FN(tape_ok, t));

  return true;
}

/*
 * Ensure that trewind sets the proper flags, and replay mode preserves our
 * values.
 */
UNIT_TEST(tape_replay) {
  struct tape *t = ctx;

  UNIT_CHECK(t->off == 0);
  UNIT_CHECK(t->len == vsize);
  UNIT_CHECK(t->replay);
  UNIT_CHECK(!t->overrun);

  for (size_t i = 0; i < vsize; i++)
    UNIT_CHECK(t->w[i] == vals[i]);

  UNIT_CHECK(UNIT_FN(tape_ok, t));

  return true;
}

/*
 * Replay mode should not change our values if they satisfy k <= n where n is
 * the bound we set.
 */
UNIT_TEST(tape_replay_draw) {
  struct tape *t = ctx;

  uint64_t b[] = {2, 4, 8};

  for (size_t i = 0; i < vsize; i++) {
    UNIT_CHECK(tchoose(t, b[i], UINT16_MAX) == vals[i]);
    UNIT_CHECK(t->off == i + 1);
    UNIT_CHECK(t->len == vsize);
  }

  UNIT_CHECK(UNIT_FN(tape_ok, t));

  return true;
}

/*
 * Attempt to draw past the replay.
 */
UNIT_TEST(tape_replay_limit) {
  struct tape *t = ctx;

  for (size_t i = 0; i < vsize; i++)
    UNIT_CHECK(tchoose(t, vals[i], UINT16_MAX) == vals[i]);

  UNIT_CHECK(tchoose(t, 10, UINT16_MAX) == 0);
  UNIT_CHECK(t->overrun);
  UNIT_CHECK(t->off == vsize);
  UNIT_CHECK(t->len == vsize);

  UNIT_CHECK(UNIT_FN(tape_ok, t));

  return true;
}

/*
 * Drawing over our bound should clamp our value. Here we draw with a zero
 * bound. We also check if the tape records our new clamped value.
 */
UNIT_TEST(tape_replay_clamp) {
  struct tape *t = ctx;

  UNIT_CHECK(tchoose(t, 0, 0) == 0);
  UNIT_CHECK(t->w[0] == 0);

  UNIT_CHECK(UNIT_FN(tape_ok, t));

  return true;
}

/* Clamps are should remain the value they were clamped to. */
UNIT_TEST(tape_replay_clamp_persist) {
  struct tape *t = ctx;

  UNIT_CHECK(UNIT_FN(tape_replay_clamp, t));

  trewind(t);

  UNIT_CHECK(tchoose(t, 10, UINT32_MAX) == 0);

  UNIT_CHECK(UNIT_FN(tape_ok, t));

  return true;
}

/* Clamp at our word's value, with our bound also at our word's value. Ensure
 * the word does not get changed. */
UNIT_TEST(tape_replay_clamp_limit) {
  struct tape *t = ctx;

  for (size_t i = 0; i < vsize; i++)
    UNIT_CHECK(tchoose(t, vals[i], vals[i]) == vals[i]);

  UNIT_CHECK(UNIT_FN(tape_ok, t));

  return true;
}

/* Clamp 1 below the limit. */
UNIT_TEST(tape_replay_clamp_limit_almost) {
  struct tape *t = ctx;

  for (size_t i = 0; i < vsize; i++)
    UNIT_CHECK(tchoose(t, vals[i] - 1, vals[i] - 1) == vals[i] - 1);

  UNIT_CHECK(UNIT_FN(tape_ok, t));

  return true;
}

/* Clamp first value and then draw normally. Only first value should be zero. */
UNIT_TEST(tape_replay_clamp_once) {
  struct tape *t = ctx;

  UNIT_CHECK(tchoose(t, 0, 0) == 0);

  for (size_t i = 1; i < vsize; i++)
    UNIT_CHECK(tchoose(t, vals[i], UINT16_MAX) == vals[i]);

  UNIT_CHECK(UNIT_FN(tape_ok, t));

  return true;
}

struct utest tests[] = {
    UNIT(tape_draw, UNIT_FIXTURE(tape)),

    UNIT(tape_overrun, UNIT_FIXTURE(tape, full), UNIT_ARG(size_t, 0)),
    UNIT(tape_overrun, UNIT_FIXTURE(tape, full), UNIT_ARG(size_t, 1)),
    UNIT(tape_overrun, UNIT_FIXTURE(tape, full)),

    UNIT(tape_replay, UNIT_FIXTURE(tape, replay)),
    UNIT(tape_replay_draw, UNIT_FIXTURE(tape, replay)),
    UNIT(tape_replay_limit, UNIT_FIXTURE(tape, replay)),
    UNIT(tape_replay_clamp, UNIT_FIXTURE(tape, replay)),
    UNIT(tape_replay_clamp_persist, UNIT_FIXTURE(tape, replay)),
    UNIT(tape_replay_clamp_limit, UNIT_FIXTURE(tape, replay)),
    UNIT(tape_replay_clamp_limit_almost, UNIT_FIXTURE(tape, replay)),
    UNIT(tape_replay_clamp_once, UNIT_FIXTURE(tape, replay)),
    {0},
};

UNIT_RUN(tests)
