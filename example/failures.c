#include <stdlib.h>
#include <sys/random.h>

#include "invar.h"

/*
 * Generators
 */
INVAR_GENERATOR(void *, gen_v3) {
  unsigned int *v = malloc(sizeof(int) * 3);
  for (int i = 0; i < 3; i++)
    v[i] = invar_draw_u32(ctx);

  invar_defer(ctx, NULL, v);
  return v;
}

/*
 * Properties
 */
INVAR_PROPERTY(must_pass) {
  invar_draw_u64(ctx);
  return true;
}

INVAR_PROPERTY(must_fail_first) { return false; }
INVAR_PROPERTY(must_fail_later) {
  uint8_t a = invar_draw_u8(ctx);

  invar_note(ctx, "a = %d", a);

  return a < 250;
}

INVAR_PROPERTY(must_abort) { abort(); }

INVAR_PROPERTY(must_segv_later) {
  uint8_t a = invar_draw_u8(ctx);

  invar_note(ctx, "a = %d", a);

  if (a > 250) (void)*(volatile int *)NULL;

  return true;
}

INVAR_PROPERTY(must_give_up) {
  for (int i = 0; i < 5; i++)
    invar_draw_u8(ctx);

  return true;
}

INVAR_PROPERTY(must_discard_some) {
  if (invar_draw_u8(ctx) < 32)
    for (int i = 0; i < 5; i++)
      invar_draw_u8(ctx);

  return true;
}

INVAR_PROPERTY(must_defer) {
  int *v = gen_v3(ctx);
  invar_note(ctx, "v = [%d, %d, %d]", v[0], v[1], v[2]);
  return true;
}

INVAR_PROPERTY(must_exit) {
  exit(0);
  return true;
}

INVAR_PROPERTY(must_be_flaky) {
  unsigned char b;
  if (getrandom(&b, 1, 0) != 1) abort();
  return b & 1;
}

INVAR_PROPERTY(two_relevant_words) {
  uint8_t a = invar_draw_u8(ctx), b = invar_draw_u8(ctx);

  invar_note(ctx, "a = %d", a);
  invar_note(ctx, "b = %d", b);

  return a < 10 || b < 100;
}

INVAR_PROPERTY(irrelevant_word) {
  uint8_t a = invar_draw_u8(ctx), b = invar_draw_u8(ctx);

  invar_note(ctx, "a = %d", a);
  invar_note(ctx, "b = %d", b);

  return a <= 10;
}

INVAR_PROPERTY(dependent_word) {
  uint32_t a = invar_draw_u32(ctx), b = invar_draw_u8(ctx);

  invar_note(ctx, "a = %u", a);
  invar_note(ctx, "b = %d", b);

  return !(a > 10 && (b != 0 || a < 50));
}

INVAR_PROPERTY(cut_list) {
  uint8_t a   = 0;
  int     n   = 0;
  bool    out = true;

  while (invar_draw_u8(ctx) != 0) {
    n++;
    if ((a = invar_draw_u8(ctx)) > 250) {
      out = false;
      break;
    }
  }

  invar_note(ctx, "n = %d, a = %d", n, a);

  return out;
}

INVAR_PROPERTY(must_fail_long) {
  int n = 0;
  while (invar_draw_more(ctx, n, 20))
    n++;

  invar_note(ctx, "n = %d", n);

  return n < 18;
}

INVAR_PROPERTY(must_leak) {
  // volatile forces the store, so the compiler cannot elide the allocation
  void *volatile leak = malloc(16);
  (void)leak;

  return true;
}

INVAR_PROPERTY(must_leak_and_fail) {
  void *volatile leak = malloc(16);
  (void)leak;

  return invar_draw_u8(ctx) < 200;
}

struct invar_property props[] = {
    INVAR_PROP(must_pass),
    INVAR_PROP(must_fail_first),
    INVAR_PROP(must_fail_later, .trials = 1000),
    INVAR_PROP(must_abort),
    INVAR_PROP(must_segv_later, .trials = 1000, .replays = -1),
    INVAR_PROP(must_give_up, .capacity = 4),
    INVAR_PROP(must_discard_some, .capacity = 4),
    INVAR_PROP(must_defer),
    INVAR_PROP(must_exit),
    INVAR_PROP(must_be_flaky),
    INVAR_PROP(two_relevant_words),
    INVAR_PROP(irrelevant_word),
    INVAR_PROP(dependent_word),
    INVAR_PROP(cut_list),
    INVAR_PROP(must_fail_long),
    INVAR_PROP(must_leak),
    INVAR_PROP(must_leak_and_fail),
    {0},

};

struct invar_specification spec = {
    .name  = "test_spec",
    .props = props,
};

INVAR_VERIFY(&spec)
