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
 */

#include <errno.h>
#include <fnmatch.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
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

#define PROP_DEFAULT_TRIALS  100
#define PROP_DEFAULT_REPLAYS 10

#define NOTES_LEN 4096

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

/* FNV-1a hashing algorithm. Further reading:
 * https://en.wikipedia.org/wiki/Fowler-Noll-Vo_hash_function */
static uint64_t hash(const char *str) {
  uint64_t hash  = 0xcbf29ce484222325; // FNV offset basis
  uint64_t prime = 0x100000001b3;      // FNV prime

  for (const unsigned char *c = (const unsigned char *)str; *c != '\0'; c++) {
    hash ^= *c;
    hash *= prime;
  }

  return hash;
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

  uint64_t seed; /* seed for the current generation run */
  uint64_t w[];
};

static void tinit(struct tape *t, size_t capacity) {
  *t     = (struct tape){0};
  t->cap = capacity;
}

static size_t tsize(size_t cap) {
  return offsetof(struct tape, w) + cap * sizeof(uint64_t);
}

static struct tape *talloc(size_t capacity) {
  struct tape *t = malloc(tsize(capacity));

  if (!t) die("failed to allocate tape");

  tinit(t, capacity);

  return t;
}

static void tfree(struct tape *t) { free(t); }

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

static void tload(struct tape *t, const uint64_t w[], size_t len) {
  if (t->cap < len) die("attempting to load a tape larger than capacity");

  t->len = len;
  memcpy(t->w, w, sizeof(uint64_t) * len);

  trewind(t);
}

/* Set `n` words to `w` starting from `i`. Build tape from `src` into `t`. */
static void tfill(struct tape *t, const struct tape *src, size_t i, uint64_t w,
                  size_t n) {
  tload(t, src->w, src->len);

  for (size_t j = i; j < i + n && j < t->len; j++)
    t->w[j] = w;
}

/* Remove `n` elements starting at `i`. Build tape from `src` in `t`. */
static void tcut(struct tape *t, const struct tape *src, size_t i, size_t n) {
  tload(t, src->w, src->len);

  if (i > src->len) return;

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

  // During generation, len == off, so we increment
  // both together.
  return t->w[t->len++, t->off++] = w;
}

static void tstream(FILE *stream, const struct tape *t) {
  char *str = malloc(b64size(t->len) + 1);

  if (!str) die("could not allocate buffer for tape dump");

  b64enc(str, t->w, t->len);
  fprintf(stream, "%s\n", str);

  free(str);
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
  struct deferral *d = malloc(sizeof(struct deferral));

  if (!d) die("failed to allocate deferral node");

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

/* Holds buffer for `invar_note` calls. buf[len] = '\0', and the buffer only
 * holds full lines (terminated with newline). Truncated means at least one line
 * was dropped due to overflow. */
struct notes {
  size_t len;
  bool   truncated;
  char   buf[NOTES_LEN];
};

struct invar_context {
  struct tape  *t;
  struct notes *n;
  struct scope  s;
};

/* Public context wrapper for scope's defer function */
void invar_defer(struct invar_context *ctx, void (*fn)(void *), void *ptr) {
  defer(&ctx->s, fn, ptr);
}

/*
 * predicate api
 */
static uint64_t bound(uint64_t raw, uint64_t n) {
  return n == UINT64_MAX ? raw : raw % (n + 1);
}

static uint64_t draw(struct tape *t, uint64_t n) {
  uint64_t w = bound(tentropy(t), n);
  return tchoose(t, w, n);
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
  bool choice = tentropy(ctx->t) % 100 < p;
  return tchoose(ctx->t, choice, 1);
}

int64_t invar_draw_range(struct invar_context *ctx, int64_t min, int64_t max) {
  if (max < min) die("range must have min <= max");

  return (int64_t)((uint64_t)min + draw(ctx->t, (uint64_t)max - (uint64_t)min));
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

  // If we overflow the buffer, we try to only keep complete lines so we set the
  // terminator back to its original position and set the truncated flag.
  if (notes->len + bytes + 2 > NOTES_LEN) {
    notes->buf[notes->len] = '\0';
    notes->truncated       = true;
    return;
  }

  // vsnprintf will append its own NUL terminator, so we must append a new line
  // and then a null terminator.
  notes->len += bytes;
  notes->buf[notes->len++] = '\n';
  notes->buf[notes->len]   = '\0';
}

/*
 * results
 */

/*
 * Struct that holds the results of the predicate and exit information of the
 * process.
 */
struct result {
  /* Exit statuses for trials to be stored in a result. FAIL and OK must stay
   * at their indexes of 0 and 1 respectively in order to preserve boolean
   * indexing.
   */
  enum verdict { FAIL, OK, SKIP, ERR } v;

  /* Describes process endings. `PENDING` must be first as it represents the
   * initial state for run. */
  enum ending { PENDING, RETURNED, EXITED, SIGNALED } e;
  int code; // Exit or signal code depending on the value of `e`.
};

static bool resultcmp(struct result a, struct result b) {
  return (a.v == b.v) && (a.e == b.e) && (a.code == b.code);
}

struct stats {
  int iter;    // Index of the current iteration.
  int skipped; // Counts the amount of discarded trials.
};

/*
 * shared memory
 */

struct shared {
  struct result r;
  struct stats  s;
  struct notes  n;
};

/* Byte offset of the tape in the shared region: the shared struct's size
 * rounded up to the tape's alignment. */
constexpr size_t TAPE_OFFSET =
    (sizeof(struct shared) + alignof(struct tape) - 1) / alignof(struct tape) *
    alignof(struct tape);

static void *shmtape(void *shm) { return ((char *)shm + TAPE_OFFSET); }

static size_t shmsize(size_t capacity) { return TAPE_OFFSET + tsize(capacity); }

/* Initialize shared memory region. */
static void *shminit(size_t capacity) {

  char *shm = mmap(NULL, shmsize(capacity), PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);

  if (shm == MAP_FAILED) die("failed to map shared memory region");

  return shm;
}

static void shmfree(void *shm, size_t capacity) {
  if (munmap(shm, shmsize(capacity)))
    die("failed to unmap shared memory region");
}

/*
 * execution
 */

/* Trial data */
struct trial {
  struct tape   *t;
  struct result *r;
  struct stats  *s;
  struct notes  *n;

  bool exhibit;

  int first;

  const struct invar_property *prop;
};

typedef enum verdict (*trial_fn)(struct trial *);

/* Isolate function in order to prevent predicates from crashing the runners. */
static void isolate(trial_fn fn, struct trial *tr) {

  struct result *r = tr->r;

  fflush(stdout);
  pid_t cpid = fork();

  if (cpid == 0) {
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

  bool signaled = WIFSIGNALED(status), exited = WIFEXITED(status);

  if (signaled) r->code = WTERMSIG(status);
  if (exited) r->code = WEXITSTATUS(status);

  // The child process may crash after the predicate has already returned (due
  // to, say, a leak), so if we notice a signal or nonzero exit code after the
  // fact, we mark the run as an error, which takes precedence over a regular
  // predicate failure, to inspect further. If the trials are run inprocess,
  // leaks are aborted via sanitizer.
  if (r->e == RETURNED && (signaled || r->code != 0)) r->v = ERR;

  if (r->e == PENDING) {
    if (signaled) r->e = SIGNALED;
    if (exited) r->e = EXITED;
  }
}

static struct result execute(trial_fn fn, struct trial *tr) {

  const struct invar_property *prop = tr->prop;
  struct result               *r    = tr->r;

  *r = (struct result){0};

  if (prop->cfg.inprocess) {
    r->v = fn(tr);
    r->e = RETURNED;
  } else {
    isolate(fn, tr);
  }

  return *r;
}

static bool attempt(struct trial *tr) {
  const struct invar_property *prop = tr->prop;

  struct invar_context ctx = {
      .t = tr->t,
      .n = tr->exhibit ? tr->n : NULL,
  };

  // Set timeout if configured for property.
  if (prop->cfg.timeout) alarm(prop->cfg.timeout);

  bool ok = prop->predicate(&ctx);

  alarm(0);

  unwind(ctx.s);

  return ok;
}

/* Run a single trial at iteration `i`. A trial that overruns the tape is
 * discarded and reported as SKIP. */
static enum verdict step(struct trial *tr, int i) {
  const struct invar_property *prop = tr->prop;
  struct tape                 *t    = tr->t;

  // Record iteration before execution for crash reporting.
  tr->s->iter = i;
  tseed(t, mix(prop->cfg.seed, i));

  bool ok = attempt(tr);

  if (t->overrun) return SKIP;

  return ok;
}

/* Run predicate based on seed and iterations, returning on first failure for
 * potential shrinking. */
static enum verdict run(struct trial *tr) {
  const struct invar_property *prop = tr->prop;
  struct stats                *s    = tr->s;

  for (int i = tr->first, passed = 0; passed < prop->cfg.trials; i++) {
    enum verdict v = step(tr, i);

    // If we discard too many trials, we give up on the property.
    if (v == SKIP && ++s->skipped == prop->cfg.trials) return SKIP;
    if (v == FAIL) return FAIL;
    if (v == OK) passed++;
  }

  return OK;
}

static enum verdict replay(struct trial *tr) {
  struct tape *t = tr->t;

  trewind(t);

  bool ok = attempt(tr);

  return t->overrun ? SKIP : ok;
}

/* Replay tape and record `note` statements to buffer. */
static void exhibit(struct trial *tr) {
  struct trial loud = *tr;
  loud.exhibit      = true;
  loud.n->len       = 0;
  loud.n->buf[0]    = '\0';
  loud.n->truncated = false;

  execute(replay, &loud);
}

static bool isflaky(struct trial *tr, struct result base) {
  const struct invar_property *prop = tr->prop;
  struct tape                 *t    = tr->t;

  bool flaky = false;

  for (int i = 0; i < prop->cfg.replays && !flaky; i++) {
    struct result a = execute(replay, tr);

    // A deterministic replay should have the same base output and the same
    // amount of words consumed.
    flaky = !resultcmp(base, a) || t->off != t->len;
  }

  return flaky;
}

/*
 * shrinking
 */

/* Evaluates candidate in shared memory. Accept a candidate if the
 * outcome matches. If accepted, copy the list in shared memory to our
 * interesting buffer, since replay mode clamps all values. */
static bool accept(struct trial *tr, struct tape *interesting,
                   struct result base) {
  struct tape *t = tr->t;

  if (tcmp(t, interesting) >= 0) return false;

  bool accepted;
  if ((accepted = resultcmp(base, execute(replay, tr))))
    // Counterexample is trimmed to what the predicate consumed.
    tload(interesting, t->w, t->off);

  return accepted;
}

/* Attempt to delete chunks of [8, 7, ..., 1] word(s), keeping the
 * smallest failing tape at a local minimum. */
static bool delete(struct trial *tr, struct tape *interesting,
                   struct result base) {
  size_t len = interesting->len;

  // We only advance i on unsuccessful cuts so that we do not skip words that
  // were slid into the ith index after a successful cut.
  for (size_t block = 8; block > 0; block--) {
    for (size_t i = 0; i < interesting->len;) {
      tcut(tr->t, interesting, i, block);
      if (!accept(tr, interesting, base)) i++;
    }
  }

  return len > interesting->len;
}

/* Attempt to zero chunks of [8, 7, ...,  1] word(s). */
static bool zero(struct trial *tr, struct tape *interesting,
                 struct result base) {
  bool zeroed = false;

  for (size_t block = 8; block > 0; block--) {
    for (size_t i = 0; i < interesting->len; i++) {
      tfill(tr->t, interesting, i, 0, block);
      zeroed |= accept(tr, interesting, base);
    }
  }

  return zeroed;
}

/* Attempt to reduce words via a binary search which finds the smallest
 * failing word at a local minimum. */
static bool reduce(struct trial *tr, struct tape *interesting,
                   struct result base) {

  bool reduced = false;

  for (size_t i = 0; i < interesting->len; i++) {
    if (interesting->w[i] == 0) continue;

    uint64_t hi = interesting->w[i];

    // binary search for the smallest value of this word that still reproduces
    // the failure. If failures aren't monotonic in this word, this finds a
    // local minimum: the value below it doesn't reproduce
    uint64_t lo = 1;
    while (lo < hi) {
      uint64_t mid = lo + (hi - lo) / 2;

      tfill(tr->t, interesting, i, mid, 1);
      if (accept(tr, interesting, base)) {
        hi      = mid;
        reduced = true;
      } else
        lo = mid + 1;
    }
  }

  return reduced;
}

static void shrink(struct trial *tr, struct result base) {
  struct tape *t = tr->t;

  struct tape *interesting = talloc(t->len);
  tload(interesting, t->w, t->len);

  bool shrunk;
  do {
    shrunk = delete(tr, interesting, base);
    shrunk |= zero(tr, interesting, base);
    shrunk |= reduce(tr, interesting, base);
  } while (shrunk);

  tload(t, interesting->w, interesting->len);

  tfree(interesting);
}

/*
 * reporting
 */

enum color {
  RESET,
  BOLD,
  RED,
  GREEN,
  YELLOW,
  NCOLORS,
};

static const char *const colors[] = {[RESET]  = "\033[0m",
                                     [BOLD]   = "\033[1m",
                                     [RED]    = "\033[1;31m",
                                     [GREEN]  = "\033[1;32m",
                                     [YELLOW] = "\033[1;33m"};

struct printer {
  FILE       *stream;
  bool        single;
  bool        dump;
  bool        loaded;
  const char *cmd;
  const char *palette[NCOLORS];
};

static void pinit(struct printer *pr) {

  const char *colorenv = getenv("NO_COLOR");

  for (int i = 0; i < NCOLORS; i++)
    pr->palette[i] =
        (!colorenv || colorenv[0] == '\0') && isatty(fileno(pr->stream))
            ? colors[i]
            : "";
}

struct result_str {
  const char *str;
  enum color  c;
};

static const struct result_str result_str[] = {
    [FAIL] = {"FAIL", RED   },
    [OK]   = {"OK",   GREEN },
    [SKIP] = {"SKIP", YELLOW},
    [ERR]  = {"ERR",  RED   },
};

constexpr int STATUS_INDENT = 2;
constexpr int VERDICT_WIDTH = 4; // length of the longest verdict string
constexpr int BODY_COLUMN   = STATUS_INDENT + VERDICT_WIDTH + 1;
constexpr int DETAIL_INDENT = BODY_COLUMN - 2;
constexpr int LABEL_WIDTH   = 10;

[[gnu::format(printf, 5, 6)]]
static void pfield(const struct printer *pr, char mark, enum color c,
                   const char *label, const char *fmt, ...) {
  fprintf(pr->stream, "%*s", DETAIL_INDENT, "");

  if (mark != ' ') fputs(pr->palette[c], pr->stream);

  fputc(mark, pr->stream);

  if (mark != ' ') fputs(pr->palette[RESET], pr->stream);

  fputc(' ', pr->stream);

  int written = fprintf(pr->stream, "%s:", label);
  int padding = LABEL_WIDTH - written < 1 ? 1 : LABEL_WIDTH - written;
  fprintf(pr->stream, "%*s", padding, "");

  va_list args;
  va_start(args, fmt);
  vfprintf(pr->stream, fmt, args);
  va_end(args);

  fputc('\n', pr->stream);
}

#define pdetail(printer, label, fmt, ...) \
  pfield(printer, ' ', RESET, label, fmt __VA_OPT__(, ) __VA_ARGS__)

#define palert(printer, c, label, fmt, ...) \
  pfield(printer, '!', c, label, fmt __VA_OPT__(, ) __VA_ARGS__)

static void phead(const struct printer             *pr,
                  const struct invar_specification *spec, char **patterns) {
  if (pr->single) return;

  fprintf(pr->stream, "Verifying '%s%s%s' (seed: 0x%016" PRIx64,
          pr->palette[BOLD], spec->name, pr->palette[RESET], spec->cfg.seed);

  if (patterns) {
    fprintf(pr->stream, ", patterns: ");

    const char *sep = "";
    for (char **pattern = patterns; *pattern; pattern++) {
      fprintf(pr->stream, "%s%s", sep, *pattern);
      sep = ", ";
    }
  }

  fprintf(pr->stream, ")\n");
}

static void pnotes(const struct printer *pr, const struct notes *n) {

  if (n->len > 0 || n->truncated)
    fprintf(pr->stream, "%*scounterexample:\n", BODY_COLUMN, "");

  const char *p = n->buf;
  while (*p != '\0') {
    const char *q = strchr(p, '\n');
    fprintf(pr->stream, "%*s|  %.*s", BODY_COLUMN, "", (int)(q - p) + 1, p);
    p = q + 1;
  }

  if (n->truncated) fprintf(pr->stream, "%*s|  ...\n", BODY_COLUMN, "");
}

static void pstatus(const struct printer *pr, enum verdict v,
                    const char *name) {
  const char *accent = pr->palette[result_str[v].c];
  const char *str    = result_str[v].str;

  fprintf(pr->stream, "%*s", STATUS_INDENT, "");

  fprintf(pr->stream, "%s%-*s%s ", accent, VERDICT_WIDTH, str,
          pr->palette[RESET]);

  fprintf(pr->stream, "%s%s%s\n", pr->palette[BOLD], name, pr->palette[RESET]);
}

static void pprop(const struct printer *pr, const struct invar_property *prop,
                  const struct result *r, const struct stats *s,
                  const struct notes *n, const struct tape *t, bool flaky) {

  if (pr->dump) {
    if (r->v == FAIL && !flaky) tstream(pr->stream, t);
    return;
  }

  pstatus(pr, r->v, prop->name);

  if (r->v == OK) return;

  if (pr->loaded) {
    if (r->v == SKIP)
      pdetail(pr, "tape", "loaded, exhausted at word %zu", t->len);
    else
      pdetail(pr, "tape", "loaded");
  } else {
    if (r->v == FAIL)
      pdetail(pr, "seed", "0x%016" PRIx64 ", iteration %d", prop->cfg.seed,
              s->iter);
    else {
      pdetail(pr, "seed", "0x%016" PRIx64, prop->cfg.seed);

      if (r->v == SKIP) pdetail(pr, "discards", "%d", s->skipped);
    }
  }

  if (flaky) palert(pr, YELLOW, "flaky", "replays did not reproduce");

  if (r->e == SIGNALED)
    palert(pr, RED, "signal", "%s", strsignal(r->code));
  else if (r->e == EXITED)
    palert(pr, YELLOW, "exited", "predicate exited early with code %d",
           r->code);
  else if (r->v == ERR)
    palert(pr, RED, "err",
           "child exited abnormally after the predicate returned; see stderr");

  if (flaky) return;

  pnotes(pr, n);

  if (pr->single || r->v != FAIL) return;

  pdetail(pr, "rerun", "%s --once %s -s 0x%016" PRIx64 ":%d", pr->cmd,
          prop->name, prop->cfg.seed, s->iter);
}

static void psum(const struct printer *pr, int ac[ERR + 1]) {
  if (pr->single) return;

  int passed  = ac[OK];
  int failed  = ac[FAIL];
  int skipped = ac[SKIP];
  int errors  = ac[ERR];

  fprintf(pr->stream, "\n%*s%d passed, %d failed, %d skipped", STATUS_INDENT,
          "", passed, failed, skipped);

  if (errors) fprintf(pr->stream, ", %d errored", errors);

  fprintf(pr->stream, " (%d properties)\n", passed + failed + skipped + errors);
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

/* Resolve the effective configuration, maintaining configuration
 * precedence. */
static struct invar_config cfgresolve(const struct invar_property *p,
                                      const struct invar_config    env,
                                      const struct invar_config    inherited) {

  // We overlay all three configurations based on precedence.
  struct invar_config cfg = overlay(inherited, overlay(p->cfg, env));

  // We prioritize a pinned seed in the property config, defaulting to our
  // inherited seed hashed with the property name.
  cfg.seed = p->cfg.seed ? p->cfg.seed : inherited.seed ^ hash(p->name);

  return cfg;
}

static bool cfgvalid(struct invar_config c) {
  return c.trials > 0 && c.capacity > 0;
}

/*
 * selection
 */

struct selection {
  char **patterns;  // patterns we are using to filter property
  bool   once;      // if we are only running one property
  bool   dump;      // if we are dumping a tape
  bool   load;      // if we are loading a tape
  int    iteration; // iteration to run

  const char *tape; // tape passed in via --load
};

/* Match by globbing the property names. */
static bool match(const char *pattern, const char *name) {
  return !fnmatch(pattern, name, 0);
}

/* Ensure each pattern in a selector has at least one match. */
static const char *unmatched(const struct invar_specification *spec,
                             struct selection                  sel) {
  if (!sel.patterns) return NULL;

  for (char **pattern = sel.patterns; *pattern; pattern++) {
    const struct invar_property *p;
    for (p = spec->props; p->predicate; p++)
      if (match(*pattern, p->name)) break;

    if (!p->predicate) return *pattern;
  }

  return NULL;
}

/* Construct a property array based on the patterns in the selector. If there
 * are no patterns, we return all properties. */
static int map(const struct invar_property *props, struct invar_property *out,
               struct selection sel) {
  int i = 0;

  for (const struct invar_property *p = props; p->predicate; p++) {
    if (!sel.patterns) {
      out[i++] = *p;
      continue;
    }

    for (char **pattern = sel.patterns; *pattern; pattern++)
      if (match(*pattern, p->name)) {
        out[i++] = *p;
        break;
      }
  }

  out[i] = (struct invar_property){0};

  return i;
}

struct plan {
  struct invar_specification spec;

  uint64_t *w;
  size_t    len;

  char **patterns;
  int    first;
  int    count;
};

/* Compute the manifest for the run. The manifest is the effective configuration
 * of the specification and every selected property, along with the first
 * iteration if applicable. `selection` array must be initialized to n + 1, with
 * n being the amount of properties in the specification. */
static struct plan plan(const struct invar_specification *spec, uint64_t *w,
                        size_t n, struct invar_config env,
                        struct selection       selector,
                        struct invar_property *selection) {
  // Construct a specification only consisting of selected properties.
  int selected = map(spec->props, selection, selector);

  // If we have the once flag, we must set the seed of the sole property we
  // selected so that this seed takes priority.
  if (selector.once && env.seed) selection[0].cfg.seed = env.seed;

  // Calculate effective config based on the following precedence:
  //
  //    env -> prop -> spec -> defaults
  //
  // Seeds are decided at the property level.
  const struct invar_config defaults = {
      .seed     = getseed(),
      .trials   = PROP_DEFAULT_TRIALS,
      .replays  = PROP_DEFAULT_REPLAYS,
      .capacity = TAPE_DEFAULT_CAP,
  };

  const struct invar_specification effective = {
      .name  = spec->name,
      .props = selection,
      .cfg   = overlay(defaults, overlay(spec->cfg, env)),
  };

  for (int i = 0; i < selected; i++) {
    selection[i].cfg = cfgresolve(&selection[i], env, effective.cfg);

    if (!cfgvalid(selection[i].cfg))
      die("configuration for %s is not valid", selection[i].name);
  }

  int first = 0;
  if (selector.iteration >= 0) {
    first = selector.iteration;

    // We only have an iteration in our selector when the `--once` flag is set,
    // and `invar_entry` rejects any pattern that matches more than one property
    // when the `--once` flag is set. Thus, it is safe to set the 0th property
    // like so, since if the invariant is violated we will not be proceeding
    // with the trials.
    selection[0].cfg.trials = 1;
  }

  return (struct plan){
      .spec     = effective,
      .patterns = selector.patterns,
      .first    = first,
      .count    = selected,

      .w   = w,
      .len = n,
  };
}

/*
 * verification
 */

/* Check a property and return a verdict. */
static enum verdict check(const struct plan           *manifest,
                          const struct invar_property *prop,
                          const struct printer        *pr) {

  struct shared *shm = shminit(prop->cfg.capacity);

  struct trial tr = {
      .prop = prop,
      .r    = &shm->r,
      .s    = &shm->s,
      .n    = &shm->n,
      .t    = shmtape(shm),

      .first = manifest->first,
  };

  tinit(tr.t, prop->cfg.capacity);

  if (manifest->w) tload(tr.t, manifest->w, manifest->len);

  struct result base = manifest->w ? execute(replay, &tr) : execute(run, &tr);

  bool flaky = false, failure = base.v == FAIL;
  if (failure) {
    flaky = isflaky(&tr, base);

    // If we don't have replays, we don't shrink since we cannot verify if the
    // predicate is flaky.
    if (!flaky && prop->cfg.replays > 0) shrink(&tr, base);
  }

  if (failure && !flaky) exhibit(&tr);

  pprop(pr, prop, &base, tr.s, tr.n, tr.t, flaky);

  shmfree(shm, prop->cfg.capacity);

  return base.v;
}

/* Verify a specification. */
static int verify(const struct plan *manifest, const struct printer *pr) {

  const struct invar_specification *spec = &manifest->spec;

  int ac[ERR + 1] = {0};

  phead(pr, spec, manifest->patterns);

  for (const struct invar_property *prop = spec->props; prop->predicate != NULL;
       prop++)
    ac[check(manifest, prop, pr)]++;

  psum(pr, ac);

  return ac[FAIL] || ac[SKIP] || ac[ERR];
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

  fprintf(
      stream,
      "Usage: %s [OPTIONS] [PATTERN...]\n"
      "  -h | --help                 display this message\n"
      "\n"
      "  -s | --seed <hex>[:<num>]   set seed for specification, setting a\n"
      "                              specific iteration requires --once\n"
      "  -t | --trials <num>         set trials for specification\n"
      "  -r | --replays <num>        set replays for specification\n"
      "\n"
      "       --once                 run single property matching a pattern,\n"
      "                              seed is used as given\n"
      "  -d | --dump                 print choice sequence in base64,\n"
      "                              requires --once\n"
      "  -l | --load <base64>        load choice sequence from base64,\n"
      "                              requires --once, cannot be combined\n"
      "                              with --seed\n"
      "\n"
      "       --no-fork              do not run in a child process\n",
      cmd);

  exit(code);
}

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

static bool iparse(const char *str, int64_t *out, intmax_t min, intmax_t max,
                   int base) {
  if (str == NULL || str[0] == '\0') return false;

  char *endptr = NULL;
  errno        = 0;
  intmax_t n   = strtoimax(str, &endptr, base);

  if (errno == ERANGE) return false;
  if (*endptr != '\0') return false;
  if (n < min || max < n) return false;

  *out = n;
  return true;
}

enum opts {
  OPT_ONCE = UCHAR_MAX + 1,
  OPT_NOFORK,
};

static void parse(int argc, char *argv[], struct invar_config *env,
                  struct selection *sel) {

  *env = (struct invar_config){0};
  *sel = (struct selection){
      .iteration = -1,
  };

  int           opt;
  struct option long_options[] = {
      {"seed",    required_argument, NULL, 's'       },
      {"trials",  required_argument, NULL, 't'       },
      {"replays", required_argument, NULL, 'r'       },
      {"dump",    no_argument,       NULL, 'd'       },
      {"load",    required_argument, NULL, 'l'       },
      {"once",    no_argument,       NULL, OPT_ONCE  },
      {"no-fork", no_argument,       NULL, OPT_NOFORK},
      {"help",    no_argument,       NULL, 'h'       },
      {NULL,      0,                 NULL, 0         },
  };

  while ((opt = getopt_long(argc, argv, "hs:t:r:dl:", long_options, NULL)) !=
         -1) {
    switch (opt) {
    case OPT_ONCE:
      sel->once = true;
      break;

    case OPT_NOFORK:
      env->inprocess = true;
      break;

    case 'h':
      usage(stdout, argv[0], 0, NULL);

    case 's':
      char     delimiter = ':';
      uint64_t seed      = 0;
      if (!uparse(optarg, &seed, UINT64_MAX, delimiter, 16) || seed == 0)
        usage(stderr, argv[0], 2, "invalid seed: %s", optarg);
      env->seed = seed;

      int64_t iter = -1;
      char   *rest = strchr(optarg, delimiter);
      if (rest)
        if (!iparse(rest + 1, &iter, 0, INT_MAX, 10))
          usage(stderr, argv[0], 2, "invalid iteration: %s", optarg);
      sel->iteration = iter;

      break;

    case 't':
      uint64_t n = 0;
      if (!uparse(optarg, &n, INT_MAX, 0, 10) || n == 0)
        usage(stderr, argv[0], 2, "invalid trial count: %s", optarg);

      env->trials = n;
      break;

    case 'r':
      int64_t x = 0;
      if (!iparse(optarg, &x, INT_MIN, INT_MAX, 10) || x < 1)
        usage(stderr, argv[0], 2, "invalid replay count: %s", optarg);

      env->replays = x;
      break;

    case 'd':
      sel->dump = true;
      break;

    case 'l':
      sel->load = true;
      sel->tape = optarg;
      break;

    case '?':
      usage(stderr, argv[0], 2, NULL);

    default:
      abort();
    }
  }

  if (!sel->once && sel->iteration >= 0)
    usage(stderr, argv[0], 2, "specifying an iteration requires --once");

  if (sel->once && argc - optind != 1)
    usage(stderr, argv[0], 2, "--once takes exactly one property name");

  if (!sel->once && (sel->dump || sel->load))
    usage(stderr, argv[0], 2, "dump/load operations require --once");

  if (env->seed && sel->load)
    usage(stderr, argv[0], 2, "--load cannot be combined with --seed");

  sel->patterns = optind < argc ? &argv[optind] : NULL;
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

  size_t size = validate(spec);

  struct invar_config env;
  struct selection    selector;

  parse(argc, argv, &env, &selector);

  struct printer pr = {
      .stream = stdout,
      .cmd    = argv[0],
      .single = selector.once,
      .dump   = selector.dump,
      .loaded = selector.load,
  };

  pinit(&pr);

  // Set up words if loading
  uint64_t *w      = NULL;
  size_t    nwords = 0;
  if (selector.load) {
    if (selector.tape[0] == '\0')
      usage(stderr, argv[0], 2, "load with no tape");

    size_t n = strlen(selector.tape);
    nwords   = b64words(n);
    w        = malloc(sizeof(uint64_t) * nwords);
    if (!w) die("could not allocate words buffer");

    if (!b64dec(selector.tape, n, w, &nwords))
      usage(stderr, argv[0], 2, "bad base64 string");
  }

  // Check if any patterns do not match any property names and error out.
  const char *unseen = unmatched(spec, selector);
  if (unseen)
    usage(stderr, argv[0], 2, "no properties match pattern %s", unseen);

  struct invar_property selection[size + 1] = {};

  const struct plan manifest = plan(spec, w, nwords, env, selector, selection);

  if (selector.once && manifest.count != 1)
    usage(stderr, argv[0], 2, "'%s' matched %d properties",
          selector.patterns[0], manifest.count);

  if (selector.load && nwords > selection[0].cfg.capacity)
    usage(stderr, argv[0], 2, "loaded tape larger than capacity");

  int o = verify(&manifest, &pr);

  free(manifest.w);

  return o;
}
