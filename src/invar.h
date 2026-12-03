#ifndef INVAR_H
#define INVAR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define INVAR_CONFIG_FIELDS(X) \
  X(uint64_t, seed)            \
  X(int, iterations)           \
  X(int, replays)              \
  X(size_t, capacity)          \
  X(bool, inprocess)           \
  X(unsigned int, timeout)

struct invar_config {
#define INVAR_X(type, name) type name;
  INVAR_CONFIG_FIELDS(INVAR_X)
#undef INVAR_X
};

struct invar_context;

[[gnu::format(printf, 2, 3)]]
void invar_note(struct invar_context *ctx, const char *fmt, ...);

/* Push callback to LIFO stack to free a generated structure after a run.
 * NULL for the fn argument defaults to free(ptr) */
void invar_defer(struct invar_context *ctx, void (*fn)(void *), void *ptr);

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

/* Define a property in the property table. Function name is stringized, and
 * config parameter can be passed as variable args. */
#define INVAR_PROP(fn, ...)                              \
  {                                                      \
    .name = #fn, .predicate = fn, .cfg = { __VA_ARGS__ } \
  }

/* Define a generator function. The body receives `ctx` which is an opaque
 * pointer with all of the information the run requires. Optionally, extra
 * arguments can be defined in variable args. */
#define INVAR_GENERATOR(type, name, ...) \
  type name(struct invar_context *ctx __VA_OPT__(, ) __VA_ARGS__)

#define INVAR_VERIFY(spec) \
  int main(int argc, char *argv[]) { return invar_entry(spec, argc, argv); }

/*
 * specification: full definition of the properties of an object.
 */
struct invar_specification {
  const char                  *name;
  const struct invar_property *props;
};

/* Uniform draws over the range of each type. */
uint8_t  invar_draw_u8(struct invar_context *ctx);
uint16_t invar_draw_u16(struct invar_context *ctx);
uint32_t invar_draw_u32(struct invar_context *ctx);
uint64_t invar_draw_u64(struct invar_context *ctx);
bool     invar_draw_bool(struct invar_context *ctx);

// Weighted coin flip, p should be a value between 0-100.
bool invar_draw_bernoulli(struct invar_context *ctx, uint64_t p);

/* Draw in [min, max]. */
int64_t invar_draw_range(struct invar_context *ctx, int64_t min, int64_t max);

int invar_entry(const struct invar_specification *spec, int argc, char *argv[]);

#endif
