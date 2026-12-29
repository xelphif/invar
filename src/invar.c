/*
 * invar.c
 *
 * Property based testing harness heavily inspired by Hypothesis. The
 * framework features rudimentary process isolation which allows us to test
 * freely without bringing the entire harness down. Seeding is derived
 * deterministically using a SplitMix64 implementation. Randomness sourced from
 * the mixing function is reduced and stored in shared memory in order to
 * preserve a run in the event of a crash. This allows us to deterministically
 * reproduce any run from the seed and iteration of a trial.
 *
 * Copyright (c) 2026 Joshua Quiroz
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "invar.h"

#define TAPE_DEFAULT_CAP 8192

#define PROP_DEFAULT_TRIALS  1000
#define PROP_DEFAULT_REPLAYS 10

#define NOTES_LEN 4096

/* Seconds that we spend on replaying a failure, and then on shrinking it. */
#ifndef PATIENCE
#define PATIENCE 10
#endif

/* Candidates that the shrinker remembers. */
#define SEEN_LEN 4096

/* Each end of a range that holds more than EDGE_MIN values is proposed once in
 * every EDGE_ODDS draws. */
#define EDGE_MIN  64
#define EDGE_ODDS 16

/*
 * utilities
 */

[[gnu::format(printf, 3, 4)]] [[noreturn]]
static void die(const char *filename, int ln, const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);

  fprintf(stderr, "%s:%d: ", filename, ln);
  vfprintf(stderr, fmt, args);
  fputc('\n', stderr);

  va_end(args);
  abort();
}

#define die(fmt, ...) die(__FILE__, __LINE__, fmt __VA_OPT__(, ) __VA_ARGS__)

/* Allocate `size` bytes or die trying. */
static void *alloc(size_t size) {
  void *ptr = malloc(size);

  if (!ptr) die("failed to allocate %zu bytes", size);

  return ptr;
}

/* FNV-1a hashing algorithm. Further reading:
 * https://en.wikipedia.org/wiki/Fowler-Noll-Vo_hash_function */
static uint64_t hash(const char *str) {
  uint64_t h     = 0xcbf29ce484222325; // FNV offset basis
  uint64_t prime = 0x100000001b3;      // FNV prime

  for (const unsigned char *c = (const unsigned char *)str; *c != '\0'; c++) {
    h ^= *c;
    h *= prime;
  }

  return h;
}

/* Seconds on a clock that is not affected by changes to the time of day. */
static double now(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts)) die("failed to read clock");

  return ts.tv_sec + ts.tv_nsec / 1e9;
}

/*
 * prng
 */

/* Get a random number from getentropy. Fallback to unix time if the
 * getentropy call fails. */
static uint64_t getseed(void) {
  uint64_t r = 0;
  if (getentropy((void *)&r, sizeof(r)) != 0) r = time(NULL) ^ getpid();

  return r;
}

/* Addressable, stateless PRNG
 * https://rosettacode.org/wiki/Pseudo-random_numbers/Splitmix64# */
static uint64_t mix(uint64_t seed, uint64_t index) {
  uint64_t z = seed + (index + 1) * 0x9e3779b97f4a7c15ULL;

  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;

  return z ^ (z >> 31);
}

/*
 * base64 (RFC 4648)
 */

static const char b64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* Byte `k` of the word array, little-endian. */
static uint8_t byteat(const uint64_t w[], size_t k) {
  return w[k / 8] >> (k % 8 * 8);
}

/* Characters needed to encode `len` words, excluding the terminator. */
static size_t b64size(size_t len) { return (len * 8 + 2) / 3 * 4; }

/* Words needed to hold the decoding of `n` characters, an upper bound. */
static size_t b64words(size_t n) { return n / 4 * 3 / 8; }

/* Encode `len` words into `out`, which must hold b64size(len) + 1 chars.
 * Returns the number of characters written. */
static size_t b64enc(char *out, const uint64_t w[], size_t len) {
  size_t n = len * 8, o = 0;

  for (size_t i = 0; i < n; i += 3) {
    uint32_t group = (uint32_t)byteat(w, i) << 16;
    if (i + 1 < n) group |= (uint32_t)byteat(w, i + 1) << 8;
    if (i + 2 < n) group |= byteat(w, i + 2);

    out[o++] = b64[group >> 18 & 63];
    out[o++] = b64[group >> 12 & 63];
    out[o++] = i + 1 < n ? b64[group >> 6 & 63] : '=';
    out[o++] = i + 2 < n ? b64[group & 63] : '=';
  }

  out[o] = '\0';
  return o;
}

/* Value of a base64 character, or -1 if it is not one. */
static int sextet(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

/* Decode `n` characters of `in` into `w`, which must hold b64words(n) words.
 * Fails on bad characters, misplaced padding, or a length that is not a whole
 * number of words. */
static bool b64dec(const char *in, size_t n, uint64_t w[], size_t *len) {
  if (n % 4 != 0) return false;

  size_t pad = 0;
  if (n > 0 && in[n - 1] == '=') pad++;
  if (n > 1 && in[n - 2] == '=') pad++;

  size_t bytes = n / 4 * 3 - pad;
  if (bytes % 8 != 0) return false;

  memset(w, 0, bytes);

  for (size_t i = 0, k = 0; i < n; i += 4) {
    uint32_t group = 0;

    for (size_t j = 0; j < 4; j++) {
      int s = i + j >= n - pad ? 0 : sextet(in[i + j]);
      if (s < 0) return false;
      group = group << 6 | s;
    }

    for (size_t j = 0; j < 3 && k < bytes; j++, k++)
      w[k / 8] |= (uint64_t)(group >> (16 - 8 * j) & 0xff) << (k % 8 * 8);
  }

  *len = bytes / 8;
  return true;
}

/*
 * choice sequence
 */

struct tape {
  /* The following must hold:
   *    During generation => off == len <= cap
   *    During replay     => off <= len <= cap */
  size_t off; /* read cursor, next word to read/write */
  size_t len; /* words recorded */
  size_t cap; /* capacity in words */

  bool overrun; /* tape exceeded flag */
  bool replay;  /* replay flag */

  /* structures may reach size / full of their maximum during generation */
  uint64_t size;
  uint64_t full;

  uint64_t  seed; /* seed for the current generation run */
  uint64_t *w;
};

static struct tape tinit(size_t capacity, uint64_t *w) {
  struct tape t = {0};
  t.cap         = capacity;
  t.w           = w;
  t.size        = 1;
  t.full        = 1;

  return t;
}

/* Rewind tape for replays without affecting the length. */
static void trewind(struct tape *t) {
  t->off     = 0;
  t->overrun = false;
  t->replay  = true;
}

/* Seed tape and clear for new trial. */
static void tseed(struct tape *t, uint64_t seed) {
  t->off     = 0;
  t->len     = 0;
  t->overrun = false;
  t->replay  = false;
  t->seed    = seed;
}

/* Let structures grow over the first three quarters of the trials, so that
 * simple failures are found before complex ones. The rest of them run at full
 * size, as bugs near a limit would hardly be tested otherwise. */
static void tgrow(struct tape *t, uint64_t iter, uint64_t trials) {
  t->full = trials - trials / 4;
  t->size = iter < t->full ? iter + 1 : t->full;
}

/* Replace contents with `len` words from `w`, ready to be replayed. */
static void tload(struct tape *t, const uint64_t w[], size_t len) {
  if (t->cap < len) die("attempting to load a tape larger than capacity");

  t->len = len;
  memcpy(t->w, w, sizeof(uint64_t) * len);

  trewind(t);
}

/* Set `n` words to `w` starting from `i`. */
static void tfill(struct tape *t, size_t i, uint64_t w, size_t n) {
  for (size_t j = i; j < i + n && j < t->len; j++)
    t->w[j] = w;
}

/* Remove `n` elements starting at `i`. */
static void tcut(struct tape *t, size_t i, size_t n) {
  if (i > t->len) return;

  n = n > t->len - i ? t->len - i : n;

  memmove(t->w + i, t->w + i + n, (t->len - i - n) * sizeof(uint64_t));
  t->len -= n;
}

/* Compare tapes in shortlex order. */
static int tcmp(const struct tape *a, const struct tape *b) {
  if (a->len != b->len) return a->len > b->len ? 1 : -1;

  for (size_t i = 0; i < a->len; i++)
    if (a->w[i] != b->w[i]) return a->w[i] > b->w[i] ? 1 : -1;

  return 0;
}

/* Derive entropy using the word's index in the tape and the seed. */
static uint64_t tentropy(const struct tape *t) { return mix(t->seed, t->off); }

/* Draw a 64 bit word in [0, n] from the choice sequence tape. `w` is the word
 * to record, which is typically bounded or mapped by a caller.
 *
 * During generation, we write the value to the tape, ensuring that length and
 * offset are equal.
 *
 * During replay, off <= len. Values are read pregenerated from the tape, and
 * each draw clamps the word in the tape to that draw's bound.
 *
 * If we arrive at our tape's capacity during generation, or our offset equals
 * our tape's length during replay, then we are in an overrun and our tape has
 * "run out". Once this is the case, we return 0 indefinitely. */
static uint64_t tchoose(struct tape *t, uint64_t w, uint64_t n) {
  if (t->off < t->len) {
    if (t->w[t->off] > n) t->w[t->off] = n;
    return t->w[t->off++];
  }

  // Return zero if we reach the end of the tape during generation or replay.
  if (t->replay || t->len == t->cap) {
    t->overrun = true;
    return 0;
  }

  // During generation off == len, so both advance together.
  t->w[t->len++] = w;
  t->off         = t->len;

  return w;
}

/*
 * context
 */

struct deferral {
  void (*fn)(void *);
  void            *ptr;
  struct deferral *next;
};

struct scope {
  struct deferral *head;
};

static void defer(struct scope *s, void (*fn)(void *), void *ptr) {
  struct deferral *d = alloc(sizeof(struct deferral));

  d->fn  = fn ? fn : free;
  d->ptr = ptr;

  d->next = s->head;
  s->head = d;
}

static void unwind(struct scope s) {
  while (s.head) {
    struct deferral *d = s.head;
    s.head             = d->next;

    d->fn(d->ptr);
    free(d);
  }
}

/* Holds buffer for `invar_note` calls. The first len bytes are full lines, each
 * terminated with a newline. They are not a string, since a note may hold any
 * byte. Truncated means at least one line was dropped due to overflow. */
struct notes {
  size_t len;
  bool   truncated;
  char   buf[NOTES_LEN];
};

static void nclear(struct notes *n) {
  n->len       = 0;
  n->truncated = false;
}

struct invar_context {
  struct tape   *t;
  struct notes  *n;
  struct result *r;
  struct scope   s;

  int err; // Copy of stderr while it is muted, otherwise -1.
};

/* Public context wrapper for scope's defer function */
void invar_defer(struct invar_context *ctx, void (*fn)(void *), void *ptr) {
  defer(&ctx->s, fn, ptr);
}

void *invar_alloc(struct invar_context *ctx, size_t size) {
  void *ptr = memset(alloc(size), 0, size);
  invar_defer(ctx, NULL, ptr);

  return ptr;
}

/*
 * predicate api
 */

/* Reduce a raw word to [0, n]. */
static uint64_t bound(uint64_t raw, uint64_t n) {
  return n == UINT64_MAX ? raw : raw % (n + 1);
}

/* Proposal in [0, n] for the word at the cursor. */
static uint64_t uniform(const struct tape *t, uint64_t n) {
  return bound(tentropy(t), n);
}

/* Proposal in [0, n] which favors both ends, since bugs tend to hide there and
 * a wide range would almost never reach them. The same goes for `mid`, unless
 * it is 0. Narrow ranges stay uniform, so that choosing from a table does not
 * favor its first and last entries. */
static uint64_t edged(const struct tape *t, uint64_t n, uint64_t mid) {
  if (n < EDGE_MIN) return uniform(t, n);

  uint64_t r = tentropy(t);

  switch (r % EDGE_ODDS) {
  case 0:
    return 0;
  case 1:
    return n;
  case 2:
    if (mid) return mid;
    [[fallthrough]];
  default:
    return bound(mix(r, 0), n);
  }
}

static uint64_t draw(struct tape *t, uint64_t n) {
  return tchoose(t, edged(t, n, 0), n);
}

uint64_t invar_draw_u64(struct invar_context *ctx) {
  return draw(ctx->t, UINT64_MAX);
}
uint32_t invar_draw_u32(struct invar_context *ctx) {
  return draw(ctx->t, UINT32_MAX);
}
uint16_t invar_draw_u16(struct invar_context *ctx) {
  return draw(ctx->t, UINT16_MAX);
}
uint8_t invar_draw_u8(struct invar_context *ctx) {
  return draw(ctx->t, UINT8_MAX);
}
bool invar_draw_bool(struct invar_context *ctx) { return draw(ctx->t, 1); }

/* Weighted coin flip, p should be a value between 0-100. */
bool invar_draw_bernoulli(struct invar_context *ctx, uint64_t p) {
  if (p > 100) die("p should be a percentage value in the range [0, 100]");

  // The outcome is certain, so there is nothing for a replay to choose. Running
  // out of tape still returns false, as it does for any other draw.
  if (p == 0 || p == 100) {
    draw(ctx->t, 0);
    return p == 100 && !ctx->t->overrun;
  }

  return tchoose(ctx->t, uniform(ctx->t, 99) < p, 1);
}

/* The part of `max` that the current trial may reach, which is at least 1. */
static uint64_t limit(const struct tape *t, uint64_t max) {
  // Split up, as max * size could overflow.
  uint64_t n = max / t->full * t->size + max % t->full * t->size / t->full;

  return n ? n : max > 0;
}

/* A length is uniform if, out of the n lengths that remain, we stop at this one
 * with a probability of 1/n. */
bool invar_draw_more(struct invar_context *ctx, size_t i, size_t max) {
  struct tape *t    = ctx->t;
  uint64_t     n    = limit(t, max);
  bool         more = i < n && uniform(t, n - i) != 0;

  // Replays are only bound by max, so they do not depend on the iteration.
  return tchoose(t, more, i < max);
}

/* The words of a range that holds both signs are 0 to max, followed by -1 to
 * min. Within each half a larger word is further from zero, which is what the
 * binary search of the shrinker relies on. */
int64_t invar_draw_range(struct invar_context *ctx, int64_t min, int64_t max) {
  if (max < min) die("range must have min <= max");

  // Unsigned arithmetic wraps around, which makes this safe for any range.
  struct tape *t = ctx->t;
  uint64_t     n = (uint64_t)max - (uint64_t)min;

  if (min >= 0) return (uint64_t)min + draw(t, n);
  if (max <= 0) return (uint64_t)max - draw(t, n);

  uint64_t w = tchoose(t, edged(t, n, max), n);

  return w <= (uint64_t)max ? w : (uint64_t)max - w;
}

int8_t invar_draw_i8(struct invar_context *ctx) {
  return invar_draw_range(ctx, INT8_MIN, INT8_MAX);
}
int16_t invar_draw_i16(struct invar_context *ctx) {
  return invar_draw_range(ctx, INT16_MIN, INT16_MAX);
}
int32_t invar_draw_i32(struct invar_context *ctx) {
  return invar_draw_range(ctx, INT32_MIN, INT32_MAX);
}
int64_t invar_draw_i64(struct invar_context *ctx) {
  return invar_draw_range(ctx, INT64_MIN, INT64_MAX);
}

/* How many steps fit in a span, limited to what a double can count exactly. */
static int64_t steps(double span, double step) {
  double n = span / step;

  return n < 0x1p53 ? (int64_t)n : INT64_C(1) << 53;
}

/* Scaling a random integer into the range would shrink to values that only
 * differ from a round number in their last digits. We draw the size of a step
 * and the number of steps to take from zero instead, so that a small word is a
 * number with few digits. */
double invar_draw_float(struct invar_context *ctx, double min, double max) {
  if (!isfinite(min) || !isfinite(max) || min > max)
    die("float range must be finite with min <= max");

  double origin = min > 0 ? min : max < 0 ? max : 0;
  double below = origin - min, above = max - origin;

  // A step is 1 at first, unless the range is too wide or too narrow for that.
  int e;
  frexp(below > above ? below : above, &e);
  e = e > 53 ? e - 53 : e < 0 ? e : 0;

  double  step = ldexp(1, e - (int)draw(ctx->t, 63));
  int64_t n    = invar_draw_range(ctx, -steps(below, step), steps(above, step));
  double  x    = origin + n * step;

  // The sum may be rounded past a bound.
  return x < min ? min : x > max ? max : x;
}

/* Record 'note' calls into notes buffer in shared memory, which display
 * counterexamples after shrinking. */
[[gnu::format(printf, 2, 3)]]
void invar_note(struct invar_context *ctx, const char *fmt, ...) {
  struct notes *notes = ctx->n;

  if (!notes || notes->truncated) return;

  va_list args;
  va_start(args, fmt);
  int bytes =
      vsnprintf(notes->buf + notes->len, NOTES_LEN - notes->len, fmt, args);
  va_end(args);

  if (bytes < 0) die("error printing to notes buffer");

  // We only keep complete lines. What does not fit stays behind the first len
  // bytes, where it is ignored.
  if (notes->len + bytes >= NOTES_LEN) {
    notes->truncated = true;
    return;
  }

  // The new line takes the place of the terminator from vsnprintf.
  notes->buf[notes->len + bytes] = '\n';
  notes->len += bytes + 1;
}

/*
 * results
 */

/*
 * Struct that holds the results of the predicate and exit information of the
 * process.
 */
struct result {
  /* Verdict of a run. FAIL must be first, since it is what remains when a child
   * dies before the predicate returns. */
  enum verdict { FAIL, OK, SKIP, ERR } v;

  /* Describes process endings. `PENDING` must be first as it represents the
   * initial state for run. */
  enum ending { PENDING, RETURNED, EXITED, SIGNALED } e;
  int code; // Exit or signal code depending on the value of `e`.

  int  expects; // Signal that must end the predicate for it to pass, or 0.
  bool missed;  // Whether the predicate returned in spite of that.
};

/* How far a run has come. It outlives the child, so that we know which
 * iteration a crash belongs to. */
struct progress {
  uint64_t iter;    // Index of the current iteration.
  int      passed;  // Counts the amount of passing trials.
  int      skipped; // Counts the amount of discarded trials.
};

/* Count a trial that did not fail, and move on to the next iteration. */
static void advance(struct progress *p, enum verdict v) {
  if (v == OK)
    p->passed++;
  else
    p->skipped++;

  p->iter++;
}

static bool resulteq(struct result a, struct result b) {
  return (a.v == b.v) && (a.e == b.e) && (a.code == b.code) &&
         (a.expects == b.expects) && (a.missed == b.missed);
}

/*
 * shared memory
 */

struct shared {
  struct result   r;
  struct progress p;
  struct notes    n;
  struct tape     t;

  uint64_t w[];
};

static size_t shmsize(size_t capacity) {
  return sizeof(struct shared) + sizeof(uint64_t) * capacity;
}

/* Map shared memory region, and set up the tape to record into it. */
static struct shared *shminit(size_t capacity) {
  struct shared *shm = mmap(NULL, shmsize(capacity), PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_ANONYMOUS, -1, 0);

  if (shm == MAP_FAILED) die("failed to map shared memory region");

  shm->t = tinit(capacity, shm->w);

  return shm;
}

static void shmfree(struct shared *shm, size_t capacity) {
  if (munmap(shm, shmsize(capacity)))
    die("failed to unmap shared memory region");
}

/*
 * execution
 */

/* Trial data */
struct trial {
  struct shared *shm;
  struct notes  *n;      // where to record notes, NULL to drop them
  int            trials; // how many trials have to pass
  uint64_t       end;    // iteration that a sweep stops at
  bool           quiet;  // whether to mute stderr, unless we record notes

  const struct invar_property *prop;
};

typedef enum verdict (*trial_fn)(struct trial *);

/* Redirect stderr to /dev/null. Returns a copy to restore it from, or -1 if
 * there is nothing to mute. */
static int mute(void) {
  int saved = dup(STDERR_FILENO);
  if (saved == -1) return -1;

  int null = open("/dev/null", O_WRONLY);
  if (null == -1) die("failed to open /dev/null: %s", strerror(errno));

  dup2(null, STDERR_FILENO);
  close(null);

  return saved;
}

static void unmute(int saved) {
  if (saved == -1) return;

  dup2(saved, STDERR_FILENO);
  close(saved);
}

/* Isolate function in order to prevent predicates from crashing the runners. */
static void isolate(trial_fn fn, struct trial *tr) {

  struct result *r = &tr->shm->r;

  // Both are inherited from whoever started us. Ignoring SIGCHLD makes waitpid
  // fail, and ignoring SIGALRM disables timeouts.
  signal(SIGCHLD, SIG_DFL);
  signal(SIGALRM, SIG_DFL);

  fflush(stdout);
  pid_t cpid = fork();

  if (cpid == 0) {
    if (tr->quiet && !tr->n) mute();

    r->v = fn(tr);
    r->e = RETURNED;
    exit(EXIT_SUCCESS);
  }

  if (cpid == -1) die("failed to fork process");

  int   status;
  pid_t pid;
  do {
    pid = waitpid(cpid, &status, 0);
  } while (pid == -1 && errno == EINTR);

  if (pid == -1) die("failed to read status from child: %s", strerror(errno));

  bool signaled = WIFSIGNALED(status);

  r->code = signaled ? WTERMSIG(status) : WEXITSTATUS(status);

  // The child process may crash after the predicate has already returned (due
  // to, say, a leak), so if we notice a signal or nonzero exit code after the
  // fact, we mark the run as an error, which takes precedence over a regular
  // predicate failure, to inspect further. If the trials are run inprocess,
  // leaks are aborted via sanitizer.
  if (r->e == RETURNED && r->code != 0) r->v = ERR;

  if (r->e == PENDING) r->e = signaled ? SIGNALED : EXITED;

  // The predicate asked for this, so it is how the trial passes.
  if (r->e == SIGNALED && r->code == r->expects && !r->missed)
    r->v = tr->shm->t.overrun ? SKIP : OK;
}

static struct result execute(trial_fn fn, struct trial *tr) {

  const struct invar_property *prop = tr->prop;
  struct result               *r    = &tr->shm->r;

  *r = (struct result){0};

  if (prop->cfg.inprocess) {
    r->v = fn(tr);
    r->e = RETURNED;
  } else {
    isolate(fn, tr);
  }

  return *r;
}

void invar_expect(struct invar_context *ctx, int sig) {
  // SIGALRM is how a trial times out, so expecting it would let a hang pass.
  if (sig <= 0 || sig >= NSIG || sig == SIGALRM)
    die("cannot expect signal %d", sig);

  bool muted = ctx->r->expects != 0;

  ctx->r->expects = sig;

  if (muted) return;

  // Every trial would have the operation complain about the misuse that we are
  // after. We only want to see it for the final counterexample.
  if (!ctx->n) ctx->err = mute();
}

/* Run the predicate over the tape, which is either being recorded or replayed.
 * A trial that overruns the tape is discarded and reported as SKIP. */
static enum verdict attempt(struct trial *tr) {
  const struct invar_property *prop = tr->prop;
  struct result               *r    = &tr->shm->r;

  struct invar_context ctx = {
      .t   = &tr->shm->t,
      .n   = tr->n,
      .r   = r,
      .err = -1,
  };

  r->expects = 0;
  r->missed  = false;

  // Set timeout if configured for property.
  if (prop->cfg.timeout) alarm(prop->cfg.timeout);

  bool ok = prop->predicate(&ctx);

  // An operation that should have refused may have corrupted memory instead, in
  // which case cleaning up is likely to abort. That must not pass for the
  // signal that we expected.
  r->missed = r->expects != 0;

  unmute(ctx.err);
  unwind(ctx.s);

  alarm(0);

  if (tr->shm->t.overrun) return SKIP;

  // Returning is a failure no matter the value if we expected a signal.
  return ok && !r->missed ? OK : FAIL;
}

/* Seed the tape for the current iteration. */
static void begin(struct trial *tr) {
  const struct invar_config *cfg  = &tr->prop->cfg;
  uint64_t                   iter = tr->shm->p.iter;

  tseed(&tr->shm->t, mix(cfg->seed, iter));
  tgrow(&tr->shm->t, iter, cfg->trials);
}

/* Run the remaining trials, returning on first failure for potential
 * shrinking. If we discard too many of them, we give up on the property. */
static enum verdict run(struct trial *tr) {
  struct progress *p = &tr->shm->p;

  while (p->passed < tr->trials) {
    if (p->skipped == tr->trials) return SKIP;

    begin(tr);

    enum verdict v = attempt(tr);
    if (v == FAIL) return FAIL;

    advance(p, v);
  }

  return OK;
}

/* Run iterations up to `end`, only to see how the child exits. */
static enum verdict sweep(struct trial *tr) {
  for (struct progress *p = &tr->shm->p; p->iter != tr->end; p->iter++) {
    begin(tr);
    if (attempt(tr) == FAIL) return FAIL;
  }

  return OK;
}

/* Execute a function that runs several trials. An expected signal takes the
 * child with it, so the remaining trials continue in another. */
static struct result complete(trial_fn fn, struct trial *tr) {
  struct result r;

  while ((r = execute(fn, tr)).e == SIGNALED && r.v != FAIL)
    advance(&tr->shm->p, r.v);

  return r;
}

/* An error such as a leak only shows when the child exits, after any number of
 * trials. Look for one that causes it on its own, by halving the iterations
 * that it has to be among. If there is one, its tape and result are left
 * behind. */
static bool pinpoint(struct trial *tr, uint64_t first, struct result *r) {
  struct progress *p  = &tr->shm->p;
  uint64_t         lo = first, hi = tr->trials == 1 ? first + 1 : p->iter + 1;

  while (hi - lo > 1) {
    uint64_t mid = lo + (hi - lo) / 2;

    p->iter = lo;
    tr->end = mid;

    if (complete(sweep, tr).v == ERR)
      hi = mid;
    else
      lo = mid;
  }

  p->iter = lo;
  tr->end = lo + 1;

  struct result found = complete(sweep, tr);

  p->iter = lo;

  if (found.v != ERR) return false;

  *r = found;
  return true;
}

static enum verdict replay(struct trial *tr) {
  trewind(&tr->shm->t);

  return attempt(tr);
}

/* Replay tape and record `note` statements to buffer. */
static void exhibit(struct trial *tr) {
  struct notes *n = &tr->shm->n;
  nclear(n);
  tr->n = n;

  execute(replay, tr);

  tr->n = NULL;
}

static bool isflaky(struct trial *tr, struct result base) {
  const struct invar_property *prop = tr->prop;
  struct tape                 *t    = &tr->shm->t;

  double deadline = now() + PATIENCE;

  for (int i = 0; i < prop->cfg.replays && (i == 0 || now() < deadline); i++) {
    struct result r = execute(replay, tr);

    // A deterministic replay should have the same base output and the same
    // amount of words consumed.
    if (!resulteq(base, r) || t->off != t->len) return true;
  }

  return false;
}

/* What we know about a property once it was checked. */
struct outcome {
  struct result r;
  bool          found; // whether the tape holds the trial to blame
  bool          flaky; // whether replaying it gave a different result
  bool          rough; // whether we ran out of time to shrink it
};

/*
 * shrinking
 */

struct shrinker {
  struct trial *tr;
  struct result base;

  struct tape best;
  struct tape scratch;

  double deadline;
  bool   stopped; // Whether a candidate was left out as time ran out.

  uint64_t seen[SEEN_LEN]; // Hashes of candidates that were evaluated.
};

/* Whether a tape was evaluated before, recording it if not. Older hashes are
 * overwritten, in which case a tape is merely evaluated again. */
static bool isseen(struct shrinker *s, const struct tape *t) {
  uint64_t h = mix(t->len, 0);
  for (size_t i = 0; i < t->len; i++)
    h = mix(h ^ t->w[i], i);

  if (s->seen[h % SEEN_LEN] == h) return true;

  s->seen[h % SEEN_LEN] = h;
  return false;
}

/* Copy the best tape into scratch, ready to be edited and considered. */
static struct tape *candidate(struct shrinker *s) {
  tload(&s->scratch, s->best.w, s->best.len);

  return &s->scratch;
}

/* Evaluates candidate in shared memory. Accept a candidate if the
 * outcome matches. If accepted, copy the list in shared memory to our
 * best buffer, since replay mode clamps all values. */
static bool consider(struct shrinker *s) {
  struct tape *t       = &s->tr->shm->t;
  struct tape *best    = &s->best;
  struct tape *scratch = &s->scratch;

  if (s->stopped) return false;
  if (tcmp(scratch, best) >= 0 || isseen(s, scratch)) return false;
  if ((s->stopped = now() >= s->deadline)) return false;

  tload(t, scratch->w, scratch->len);
  if (!resulteq(s->base, execute(replay, s->tr))) return false;

  // Counterexample is trimmed to what the predicate consumed.
  tload(best, t->w, t->off);

  return true;
}

/* Attempt to delete `n` words at `i`. If that fails, we also lower the word in
 * front of them by one. A generator that draws a length before its elements
 * would otherwise ask for more elements than there are left. */
static bool cut(struct shrinker *s, size_t i, size_t n) {
  tcut(candidate(s), i, n);
  if (consider(s)) return true;

  if (i == 0 || s->best.w[i - 1] == 0) return false;

  struct tape *c = candidate(s);
  tcut(c, i, n);
  c->w[i - 1]--;

  return consider(s);
}

/* Attempt to delete chunks of [8, 7, ..., 1] word(s), keeping the
 * smallest failing tape at a local minimum. */
static bool delete(struct shrinker *s) {
  struct tape *best = &s->best;
  size_t       len  = best->len;

  // We only advance i on unsuccessful cuts so that we do not skip words that
  // were slid into the ith index after a successful cut.
  for (size_t block = 8; block > 0; block--) {
    for (size_t i = 0; i + block <= best->len;) {
      if (!cut(s, i, block)) i++;
    }
  }

  return len > best->len;
}

/* Attempt to zero chunks of [8, 7, ...,  1] word(s). */
static bool zero(struct shrinker *s) {
  struct tape *best   = &s->best;
  bool         zeroed = false;

  for (size_t block = 8; block > 0; block--) {
    for (size_t i = 0; i + block <= best->len; i++) {
      tfill(candidate(s), i, 0, block);
      zeroed |= consider(s);
    }
  }

  return zeroed;
}

/* Attempt to lower words `i` and `j` to the same value, via a binary search for
 * the smallest one that still fails. If failures are not monotonic in these
 * words, this finds a local minimum: the value below it does not fail. */
static bool lower(struct shrinker *s, size_t i, size_t j) {
  bool     lowered = false;
  uint64_t lo = 0, hi = s->best.w[i];

  // An accepted candidate may have been trimmed to less than j words.
  while (lo < hi && j < s->best.len) {
    uint64_t     mid = lo + (hi - lo) / 2;
    struct tape *c   = candidate(s);
    c->w[i] = c->w[j] = mid;

    if (consider(s)) {
      hi      = mid;
      lowered = true;
    } else
      lo = mid + 1;
  }

  return lowered;
}

/* Attempt to lower each word, on its own and along with each word equal to it.
 * The latter is for failures that need the same value twice, such as a
 * duplicate key. Most words are a 0 or a 1, so those are not worth pairing. */
static bool reduce(struct shrinker *s) {
  const struct tape *best    = &s->best;
  bool               reduced = false;

  for (size_t i = 0; i < best->len; i++) {
    reduced |= lower(s, i, i);

    for (size_t j = i + 1; j < best->len; j++)
      if (best->w[i] > 1 && best->w[i] == best->w[j]) reduced |= lower(s, i, j);
  }

  return reduced;
}

/* Attempt to sort neighboring words. A list may flip a coin for each element,
 * so we also try words that are up to four apart. */
static bool sort(struct shrinker *s) {
  const struct tape *best   = &s->best;
  bool               sorted = false;

  for (size_t gap = 1; gap <= 4; gap++) {
    for (size_t i = 0; i + gap < best->len; i++) {
      if (best->w[i] <= best->w[i + gap]) continue;

      struct tape *c = candidate(s);
      c->w[i]        = best->w[i + gap];
      c->w[i + gap]  = best->w[i];
      sorted |= consider(s);
    }
  }

  return sorted;
}

static bool (*const passes[])(struct shrinker *) = {delete, zero, reduce, sort};

#define PASSES (sizeof(passes) / sizeof(*passes))

/* Shrink the failure on the tape. Returns false if we ran out of time. */
static bool shrink(struct trial *tr, struct result base) {
  struct tape *t = &tr->shm->t;
  size_t       n = t->len;

  // The predicate fails without drawing anything, so there is nothing to
  // shrink.
  if (n == 0) return true;

  uint64_t *w = alloc(sizeof(uint64_t) * n * 2);

  struct shrinker s = {
      .tr      = tr,
      .base    = base,
      .best    = tinit(n, w),
      .scratch = tinit(n, w + n),

      .deadline = now() + PATIENCE,
  };
  tload(&s.best, t->w, t->len);

  // We are done once every pass in a row came up empty.
  for (size_t i = 0, idle = 0; idle < PASSES; i = (i + 1) % PASSES)
    idle = passes[i](&s) ? 0 : idle + 1;

  tload(t, s.best.w, s.best.len);
  free(w);

  return !s.stopped;
}

/*
 * options
 */

struct options {
  char   **patterns; // patterns we are using to filter property
  bool     single;   // if we are only running one property
  bool     dump;     // if we are dumping a tape
  bool     once;     // if we are only running the first iteration
  bool     plain;    // if we are leaving out color
  uint64_t first;    // first iteration to run

  struct invar_config env;

  uint64_t *w;
  size_t    len;
};

/*
 * reporting
 */

struct printer {
  FILE                 *stream;
  const char           *cmd;
  const struct options *o;
  bool                  color;
};

#define RESET  "\033[0m"
#define BOLD   "\033[1m"
#define RED    "\033[1;31m"
#define GREEN  "\033[1;32m"
#define YELLOW "\033[1;33m"

/* Whether to color a stream. It must be a terminal that is able to, and neither
 * the flag nor a NO_COLOR that holds anything (no-color.org) may forbid it. */
static bool colored(FILE *stream, bool plain) {
  const char *no = getenv("NO_COLOR"), *term = getenv("TERM");

  if (plain || (no && *no)) return false;

  return term && strcmp(term, "dumb") && isatty(fileno(stream));
}

/* Return the code for a style, or nothing if we are leaving out color. */
static const char *style(const struct printer *pr, const char *code) {
  return pr->color ? code : "";
}

/* Whatever belongs to a property lines up with its name. */
#define MARGIN "     "

/* Print what we are about to verify. */
static void phead(const struct printer *pr, const char *name, uint64_t seed) {
  if (pr->o->single) return;

  fprintf(pr->stream, "Verifying '%s%s%s' (seed: 0x%016" PRIx64,
          style(pr, BOLD), name, style(pr, RESET), seed);

  const char *sep = ", patterns: ";
  for (char **p = pr->o->patterns; p && *p; p++, sep = ", ")
    fprintf(pr->stream, "%s%s", sep, *p);

  fputs(")\n", pr->stream);
}

/* Print the verdict of a property. */
static void pstatus(const struct printer *pr, enum verdict v,
                    const char *name) {
  const struct {
    const char *label, *code;
  } s[] = {
      [FAIL] = {"FAIL", RED   },
      [OK]   = {"OK",   GREEN },
      [SKIP] = {"SKIP", YELLOW},
      [ERR]  = {"ERR",  RED   },
  };

  fprintf(pr->stream, "%s%-4s%s %s%s%s\n", style(pr, s[v].code), s[v].label,
          style(pr, RESET), style(pr, BOLD), name, style(pr, RESET));
}

/* Print a detail of a property. */
[[gnu::format(printf, 3, 4)]]
static void pfield(const struct printer *pr, const char *label, const char *fmt,
                   ...) {
  va_list args;
  va_start(args, fmt);

  fprintf(pr->stream, MARGIN "%s: ", label);
  vfprintf(pr->stream, fmt, args);
  fputc('\n', pr->stream);

  va_end(args);
}

/* Print where the trials came from, and how many we had to give up on. */
static void porigin(const struct printer *pr, const struct invar_property *prop,
                    const struct outcome *o, const struct shared *shm) {
  bool skipped = o->r.v == SKIP;

  if (pr->o->w && skipped)
    pfield(pr, "tape", "loaded, exhausted at word %zu", shm->t.len);
  else if (pr->o->w)
    pfield(pr, "tape", "loaded");
  else if (o->found)
    pfield(pr, "seed", "0x%016" PRIx64 ", iteration %" PRIu64, prop->cfg.seed,
           shm->p.iter);
  else
    pfield(pr, "seed", "0x%016" PRIx64, prop->cfg.seed);

  if (!pr->o->w && skipped) pfield(pr, "discards", "%d", shm->p.skipped);
}

/* Print what went wrong, unless the predicate just returned false. */
static void pcause(const struct printer *pr, const struct outcome *o) {
  const struct result *r = &o->r;

  if (o->flaky) pfield(pr, "flaky", "replays did not reproduce");

  if (r->v == FAIL && r->expects)
    pfield(pr, "expected", "%s%s", strsignal(r->expects),
           r->missed ? ", but the predicate returned" : "");

  if (r->e == SIGNALED)
    pfield(pr, "signal", "%s", strsignal(r->code));
  else if (r->e == EXITED)
    pfield(pr, "exited", "early with code %d", r->code);
  else if (r->v == ERR)
    pfield(pr, "error",
           "child exited abnormally after the predicate returned; see stderr");
}

/* Print the notes line by line. They may hold any byte, including NUL. */
static void pnotes(const struct printer *pr, const struct notes *n) {
  const char *end = n->buf + n->len;

  for (const char *p = n->buf, *q; p < end; p = q) {
    q = (const char *)memchr(p, '\n', end - p) + 1;
    fputs(MARGIN "|  ", pr->stream);
    fwrite(p, 1, q - p, pr->stream);
  }

  if (n->truncated) fputs(MARGIN "|  ...\n", pr->stream);
}

/* Print the outcome of a property, and its counterexample if there is one. */
static void pprop(const struct printer *pr, const struct invar_property *prop,
                  const struct outcome *o, const struct shared *shm) {
  pstatus(pr, o->r.v, prop->name);

  if (o->r.v == OK) return;

  porigin(pr, prop, o, shm);
  pcause(pr, o);

  if (!o->found || o->flaky) return;

  if (o->rough)
    pfield(pr, "shrink", "stopped after %d seconds, a simpler one may exist",
           PATIENCE);

  pnotes(pr, &shm->n);

  // The size of a structure depends on the number of trials.
  if (!pr->o->single)
    pfield(pr, "rerun", "%s %s -s 0x%016" PRIx64 ":%" PRIu64 " -t %d", pr->cmd,
           prop->name, prop->cfg.seed, shm->p.iter, prop->cfg.trials);
}

/* Print how many properties ended with each verdict. */
static void psum(const struct printer *pr, const int tally[ERR + 1]) {
  if (pr->o->single) return;

  fprintf(pr->stream, "\n%d passed, %d failed, %d skipped, %d errored\n",
          tally[OK], tally[FAIL], tally[SKIP], tally[ERR]);
}

/* Print a tape by itself, so that it can be loaded again. */
static void pdump(const struct tape *t) {
  char *str = alloc(b64size(t->len) + 1);

  b64enc(str, t->w, t->len);
  puts(str);

  free(str);
}

/*
 * configuration
 */

static struct invar_config overlay(struct invar_config base,
                                   struct invar_config top) {
#define X(type, name) \
  if (!top.name) top.name = base.name;
  INVAR_CONFIG_FIELDS(X)
#undef X
  return top;
}

static const struct invar_config defaults = {
    .trials   = PROP_DEFAULT_TRIALS,
    .replays  = PROP_DEFAULT_REPLAYS,
    .capacity = TAPE_DEFAULT_CAP,
};

/* env -> prop -> spec -> defaults; then the seed rule. */
static struct invar_config resolve(const struct invar_property *p,
                                   const struct invar_config    spec,
                                   const struct options *o, uint64_t runseed) {
  struct invar_config c =
      overlay(defaults, overlay(spec, overlay(p->cfg, o->env)));

  if (o->single && o->env.seed)
    c.seed = o->env.seed; // -s names this property's seed
  else if (p->cfg.seed)
    c.seed = p->cfg.seed; // pinned in the table
  else
    c.seed = runseed ^ hash(p->name);

  return c;
}

/* Capacity is limited by the size in bytes of the shared memory region, which
 * must not wrap around. */
static bool cfgvalid(struct invar_config c) {
  return c.trials > 0 && c.capacity > 0 &&
         c.capacity <= (SIZE_MAX - sizeof(struct shared)) / sizeof(uint64_t);
}

/*
 * selection
 */

/* Match by globbing the property names. */
static bool match(const char *pattern, const char *name) {
  return !fnmatch(pattern, name, 0);
}

/* Copy matching properties to out (NULL patterns = all). Returns the first
 * pattern that matched nothing, or NULL. */
static const char *pick(const struct invar_property *props, char **patterns,
                        struct invar_property *out) {
  size_t np = 0;
  while (patterns && patterns[np])
    np++;
  bool hit[np + 1] = {};

  size_t i = 0;
  for (const struct invar_property *p = props; p->predicate; p++) {
    bool take = !patterns;
    for (size_t j = 0; j < np; j++)
      if (match(patterns[j], p->name)) take = hit[j] = true;
    if (take) out[i++] = *p;
  }
  out[i] = (struct invar_property){0};

  for (size_t j = 0; j < np; j++)
    if (!hit[j]) return patterns[j];
  return NULL;
}

/*
 * verification
 */

/* Check a property and return a verdict. */
static enum verdict check(const struct options        *opts,
                          const struct invar_property *prop,
                          const struct printer        *pr) {

  struct shared *shm = shminit(prop->cfg.capacity);
  struct tape   *t   = &shm->t;

  shm->p.iter = opts->first;

  struct trial tr = {
      .prop   = prop,
      .shm    = shm,
      .trials = opts->once ? 1 : prop->cfg.trials,
  };

  struct outcome o = {0};
  if (opts->w) {
    tload(t, opts->w, opts->len);
    o.r = execute(replay, &tr);

    // Drop any words that were not consumed. Otherwise, each replay looks like
    // it consumed less than what was recorded, which we take as a sign of
    // flakiness.
    t->len = t->off;
  } else
    o.r = complete(run, &tr);

  // From here on we only repeat what was already reported once.
  tr.quiet = true;

  o.found = o.r.v == FAIL || o.r.v == ERR;
  if (o.r.v == ERR && !opts->w) o.found = pinpoint(&tr, opts->first, &o.r);

  if (o.found) {
    o.flaky = isflaky(&tr, o.r);

    // If we don't have replays, we don't shrink since we cannot verify if the
    // predicate is flaky.
    if (!o.flaky) {
      if (prop->cfg.replays > 0) o.rough = !shrink(&tr, o.r);

      exhibit(&tr);
    }
  }

  if (opts->dump && o.found && !o.flaky)
    pdump(t);
  else
    pprop(pr, prop, &o, shm);

  shmfree(shm, prop->cfg.capacity);

  return o.r.v;
}

/* Verify a specification. */
static int verify(const char *name, uint64_t seed, struct invar_property *props,
                  const struct options *opts, const struct printer *pr) {
  int tally[ERR + 1] = {0};

  phead(pr, name, seed);

  for (const struct invar_property *prop = props; prop->predicate != NULL;
       prop++)
    tally[check(opts, prop, pr)]++;

  psum(pr, tally);

  return tally[FAIL] || tally[SKIP] || tally[ERR];
}

/*
 * cli
 */
[[gnu::format(printf, 4, 5)]] [[noreturn]]
static void usage(FILE *stream, const char *cmd, int code, const char *fmt,
                  ...) {

  if (fmt) {
    va_list args;
    va_start(args, fmt);

    fprintf(stream, "%s: ", cmd);
    vfprintf(stream, fmt, args);
    fputc('\n', stream);

    va_end(args);
  }

  fprintf(stream,
          "Usage: %s [OPTIONS] [PATTERN...]\n"
          "  -h | --help                 display this message\n"
          "       --version              display the version of invar\n"
          "\n"
          "  -s | --seed <hex>[:<num>]   set seed for specification and\n"
          "                              optionally a specific iteration\n"
          "  -t | --trials <num>         set trials for specification\n"
          "  -r | --replays <num>        set replays for specification\n"
          "\n"
          "  -d | --dump                 print choice sequence in base64,\n"
          "                              requires a single property name\n"
          "  -l | --load <base64>        load choice sequence from base64,\n"
          "                              cannot be combined with --seed and\n"
          "                              requires a single property name\n"
          "\n"
          "       --no-fork              do not run in a child process\n"
          "       --no-color             do not color the report\n",
          cmd);

  exit(code);
}

/* Parse an unsigned number no larger than `max`, which ends at `delimiter` or
 * at the end of the string. */
static bool uparse(const char *str, uint64_t *out, uintmax_t max,
                   char delimiter, int base) {
  if (str == NULL || str[0] == '\0') return false;
  if (strchr(str, '-') != NULL) return false;

  char *endptr = NULL;
  errno        = 0;
  uintmax_t n  = strtoumax(str, &endptr, base);

  if (errno == ERANGE) return false;
  if (n > max) return false;

  if (*endptr != '\0' && *endptr != delimiter) return false;

  *out = n;
  return true;
}

/* Options without a short flag, which must not collide with a character. */
enum { OPT_NOFORK = UCHAR_MAX + 1, OPT_NOCOLOR, OPT_VERSION };

static struct options parse(int argc, char *argv[]) {

  struct options opts = {0};

  int         opt;
  uint64_t    n;
  const char *tape = NULL;

  struct option long_options[] = {
      {"seed",     required_argument, NULL, 's'        },
      {"trials",   required_argument, NULL, 't'        },
      {"replays",  required_argument, NULL, 'r'        },
      {"dump",     no_argument,       NULL, 'd'        },
      {"load",     required_argument, NULL, 'l'        },
      {"no-fork",  no_argument,       NULL, OPT_NOFORK },
      {"no-color", no_argument,       NULL, OPT_NOCOLOR},
      {"help",     no_argument,       NULL, 'h'        },
      {"version",  no_argument,       NULL, OPT_VERSION},
      {NULL,       0,                 NULL, 0          },
  };

  while ((opt = getopt_long(argc, argv, "hs:t:r:dl:", long_options, NULL)) !=
         -1) {
    switch (opt) {
    case OPT_NOFORK:
      opts.env.inprocess = true;
      break;

    case OPT_NOCOLOR:
      opts.plain = true;
      break;

    case 'h':
      usage(stdout, argv[0], 0, NULL);

    case OPT_VERSION:
      puts("invar " INVAR_VERSION);
      exit(0);

    case 's':
      char delimiter = ':';
      if (!uparse(optarg, &opts.env.seed, UINT64_MAX, delimiter, 16) ||
          opts.env.seed == 0)
        usage(stderr, argv[0], 2, "invalid seed: %s", optarg);

      // A repeated flag replaces the previous one, along with its iteration.
      char *rest = strchr(optarg, delimiter);
      opts.once  = rest != NULL;
      opts.first = 0;
      if (rest) {
        if (!uparse(rest + 1, &opts.first, UINT64_MAX, 0, 10))
          usage(stderr, argv[0], 2, "invalid iteration: %s", optarg);
      }

      break;

    case 't':
      if (!uparse(optarg, &n, INT_MAX, 0, 10) || n == 0)
        usage(stderr, argv[0], 2, "invalid trial count: %s", optarg);

      opts.env.trials = n;
      break;

    case 'r':
      if (!uparse(optarg, &n, INT_MAX, 0, 10) || n == 0)
        usage(stderr, argv[0], 2, "invalid replay count: %s", optarg);

      opts.env.replays = n;
      break;

    case 'd':
      opts.dump = true;
      break;

    case 'l':
      tape = optarg;
      break;

    case '?':
      usage(stderr, argv[0], 2, NULL);

    default:
      abort();
    }
  }

  if (argc - optind == 1 && !strpbrk(argv[optind], "*?[\\")) opts.single = true;

  if (!opts.single && (opts.dump || tape))
    usage(stderr, argv[0], 2,
          "dump/load operations require a single property selection");

  if (opts.env.seed && tape)
    usage(stderr, argv[0], 2, "--load cannot be combined with --seed");

  opts.patterns = optind < argc ? &argv[optind] : NULL;

  // Set up words if loading
  if (tape) {
    size_t len = strlen(tape);
    opts.len   = b64words(len);

    if (!opts.len) usage(stderr, argv[0], 2, "load with no tape");

    opts.w = alloc(sizeof(uint64_t) * opts.len);

    if (!b64dec(tape, len, opts.w, &opts.len))
      usage(stderr, argv[0], 2, "bad base64 string");
  }

  return opts;
}

/*
 * entry
 */

/* Ensure each specification has a name and at minimum one property, and that
 * each property has a name, and each property name within a specification is
 * unique. Return property count. */
static size_t validate(const struct invar_specification *spec) {
  size_t len = 0;

  if (!spec->name || !spec->props || !spec->props[0].predicate)
    die("specification needs a name and at least one property");

  for (const struct invar_property *p = spec->props; p->predicate; p++) {
    if (!p->name) die("property %td has no name", p - spec->props);
    len++;
  }

  for (const struct invar_property *p = spec->props; p->predicate; p++)
    for (const struct invar_property *q = p + 1; q->predicate; q++)
      if (!strcmp(p->name, q->name))
        die("duplicate name in specification: %s", p->name);

  return len;
}

int invar_entry(const struct invar_specification *spec, int argc,
                char *argv[]) {
  size_t         n = validate(spec);
  struct options o = parse(argc, argv);

  struct invar_property props[n + 1] = {};
  const char           *unseen       = pick(spec->props, o.patterns, props);
  if (unseen)
    usage(stderr, argv[0], 2, "no properties match pattern %s", unseen);

  uint64_t runseed = o.env.seed       ? o.env.seed
                     : spec->cfg.seed ? spec->cfg.seed
                                      : getseed();
  for (struct invar_property *p = props; p->predicate; p++) {
    p->cfg = resolve(p, spec->cfg, &o, runseed);
    if (!cfgvalid(p->cfg)) die("configuration for %s is not valid", p->name);
  }

  if (o.w && o.len > props[0].cfg.capacity)
    usage(stderr, argv[0], 2, "loaded tape larger than capacity");

  // Dumping leaves stdout to the tape. When there is none, the report explains
  // why on stderr.
  FILE          *stream = o.dump ? stderr : stdout;
  struct printer pr     = {
      .stream = stream,
      .cmd    = argv[0],
      .o      = &o,
      .color  = colored(stream, o.plain),
  };

  int rc = verify(spec->name, runseed, props, &o, &pr);
  free(o.w);
  return rc;
}
