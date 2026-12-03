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

#define PROP_DEFAULT_ITER    100
#define PROP_DEFAULT_REPLAYS 10

struct deferral {
  void (*fn)(void *);
  void            *ptr;
  struct deferral *next;
};

struct scope {
  struct deferral *head;
};

struct printer {
  bool print;
  int  count;
};

struct invar_context {
  struct tape   *t;
  struct scope   s;
  struct printer pr;
};

/*
 * Error reporting.
 */
[[gnu::format(printf, 1, 2)]] [[noreturn]]
static void die(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);

  fprintf(stderr, "[ERR] ");
  vfprintf(stderr, fmt, args);
  fputc('\n', stderr);

  va_end(args);
  abort();
}

/*
 * Output
 */

enum color {
  RESET,
  BOLD,
  RED,
  GREEN,
  YELLOW,
};

static bool        color;
static const char *colorstr(enum color c) {
  if (!color) return "";

  switch (c) {
  case RESET:
    return "\033[0m";
  case BOLD:
    return "\033[1m";
  case RED:
    return "\033[1;31m";
  case GREEN:
    return "\033[1;32m";
  case YELLOW:
    return "\033[1;33m";
  }

  return "";
}

struct result {
  /* Exit statuses for trials to be stored in a result. FAIL and OK must stay at
   * their indexes of 0 and 1 respectively in order to preserve boolean
   * indexing.
   */
  enum verdict { FAIL, OK, SKIP } v;

  bool signaled;
  bool finished;
  int  code;
};

static bool resultcmp(struct result a, struct result b) {
  return (a.finished == b.finished) && (a.signaled == b.signaled) &&
         (a.code == b.code) && (a.v == b.v);
}

struct stats {
  int iter;
  int skipped;
};

struct shared {
  struct result r;
  struct stats  s;
};

struct result_str {
  const char *str;
  enum color  c;
};

static struct result_str result_str[] = {
    [FAIL] = {"FAIL", RED},
    [OK]   = {"OK", GREEN},
    [SKIP] = {"SKIP", YELLOW},
};

static inline void result_print_header(const struct invar_property *prop,
                                       struct invar_config          cfg,
                                       struct result *r, struct stats *s,
                                       bool flaky) {

  printf("  %s%-4s%s %s%s%s", colorstr(result_str[r->v].c),
         result_str[r->v].str, colorstr(RESET), colorstr(BOLD), prop->name,
         colorstr(RESET));

  if (r->v == OK) {
    printf("\n");
    return;
  }

  if (r->v == SKIP) printf(" -- gave up after %d discards", s->skipped);

  if (flaky) printf(" (%sflaky%s)", colorstr(YELLOW), colorstr(RESET));

  printf("\n");

  if (r->v == SKIP) return;

  printf("       seed:    0x%016" PRIx64, cfg.seed);

  printf(", iteration %d", s->iter);

  printf("\n");
}

static inline void result_print_signal(int signal) {
  printf("     %s!%s signal:  %s\n", colorstr(RED), colorstr(RESET),
         strsignal(signal));
}

static inline void result_print_exit(int code) {
  printf("     %s!%s exited:  predicate exited early with code %d\n",
         colorstr(YELLOW), colorstr(RESET), code);
}

static inline void result_print(const struct invar_property *prop,
                                struct invar_config cfg, struct result *r,
                                struct stats *s, bool flaky) {
  result_print_header(prop, cfg, r, s, flaky);

  if (r->signaled)
    result_print_signal(r->code);
  else if (!r->finished)
    result_print_exit(r->code);
}

static inline void result_print_summary(int ac[3]) {
  int passed  = ac[OK];
  int failed  = ac[FAIL];
  int skipped = ac[SKIP];

  printf("\n"
         "  %s**** summary%s\n"
         "       passed:  %d\n"
         "       failed:  %d\n"
         "       skipped: %d\n"
         "       total:   %d\n",
         colorstr(BOLD), colorstr(RESET), passed, failed, skipped,
         passed + failed + skipped);
}

/*
 * Display 'note' calls, which are to display counterexamples after shrinking.
 */
[[gnu::format(printf, 2, 3)]]
void invar_note(struct invar_context *ctx, const char *fmt, ...) {
  struct printer *pr = &ctx->pr;

  if (!pr->print) return;

  if (!pr->count++) printf("\n       counterexample:\n");

  va_list args;
  va_start(args, fmt);

  printf("         ");
  vprintf(fmt, args);
  printf("\n");

  va_end(args);

  fflush(stdout);
}

/*
 * PRNG
 */

/* Get a random number from /dev/urandom. Fallback to unix time if the
 * getentropy call fails. */
static inline uint64_t getseed(void) {
  uint64_t r = 0;
  if (getentropy((void *)&r, sizeof(r)) != 0) r = time(NULL) ^ getpid();

  return r;
}

/* Addressable, stateless PRNG
 * https://rosettacode.org/wiki/Pseudo-random_numbers/Splitmix64# */
static inline uint64_t mix(uint64_t seed, uint64_t index) {
  uint64_t z = seed + (index + 1) * 0x9e3779b97f4a7c15ULL;

  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;

  return z ^ (z >> 31);
}

/* FNV-1a hashing algorithm. Further reading:
 * https://en.wikipedia.org/wiki/Fowler-Noll-Vo_hash_function */
static inline uint64_t hash(const char *str) {
  uint64_t hash  = 0xcbf29ce484222325; // FNV offset basis
  uint64_t prime = 0x100000001b3;      // FNV prime

  for (const unsigned char *c = (const unsigned char *)str; *c != '\0'; c++) {
    hash ^= *c;
    hash *= prime;
  }

  return hash;
}

/*
 * Configuration
 */
static struct invar_config overlay(struct invar_config base,
                                   struct invar_config top) {
#define X(type, name) \
  if (!top.name) top.name = base.name;
  INVAR_CONFIG_FIELDS(X)
#undef X
  return top;
}

/*
 * Choice sequence
 */
struct tape {
  size_t   off;     /* read cursor, next word to read/write */
  size_t   len;     /* words recorded, off <= len <= cap */
  size_t   cap;     /* capacity in words */
  bool     overrun; /* tape exceeded flag */
  bool     replay;  /* replay flag */
  uint64_t seed;    /* seed for the current generation run */
  uint64_t w[];
};

static void tinit(struct tape *t, size_t capacity) { t->cap = capacity; }

// Rewind tape for replays without affecting the length.
static inline void trewind(struct tape *t) {
  t->off     = 0;
  t->overrun = false;
  t->replay  = true;
}

// Seed tape and clear for new trial.
static inline void tseed(struct tape *t, uint64_t seed) {
  t->off     = 0;
  t->len     = 0;
  t->overrun = false;
  t->replay  = false;
  t->seed    = seed;
}

static size_t tsize(size_t cap) {
  return offsetof(struct tape, w) + cap * sizeof(uint64_t);
}

static void tcopy(struct tape *dest, const struct tape *src) {
  if (dest->cap < src->len) die("attempting to copy a tape larger than dest");

  dest->len = src->len;
  memcpy(dest->w, src->w, sizeof(uint64_t) * src->len);
}

/* Derive entropy using the word's index in the tape and the seed. */
static uint64_t tentropy(struct tape *t) { return mix(t->seed, t->off); }

/*
 * Draw a 64 bit word in [0, n] from the choice sequence tape.
 * During generation, we write the value to the tape. During replay, we read the
 * already derived indexes until we reach the length of the tape. We also clamp
 * values based on their respective type where the bound is provided by `n`, in
 * the event of a word with a larger value than what the type can represent is
 * moved into place. Once we are past the end of the replay, or at the end of
 * the tape during generation, set the overrun flag and return 0. `w` is
 * provided by the caller as a choice rather than a raw value like the one
 * provided by entropy.
 */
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

/*
 * Memory lifetime management.
 */

void invar_defer(struct invar_context *ctx, void (*fn)(void *), void *ptr) {
  struct scope *s = &ctx->s;

  struct deferral *d = malloc(sizeof(struct deferral));

  if (!d) die("failed to allocate deferral node");

  d->fn  = fn ? fn : free;
  d->ptr = ptr;

  d->next = s->head;
  s->head = d;
}

static inline void unwind(struct scope s) {
  while (s.head) {
    struct deferral *d = s.head;
    s.head             = d->next;

    d->fn(d->ptr);
    free(d);
  }
}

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

// Weighted coin flip, p should be a value between 0-100.
bool invar_draw_bernoulli(struct invar_context *ctx, uint64_t p) {
  if (p > 100) die("p should be a percentage value in the range [0, 100]");
  bool choice = tentropy(ctx->t) % 100 < p;
  return tchoose(ctx->t, choice, 1);
}

int64_t invar_draw_range(struct invar_context *ctx, int64_t min, int64_t max) {
  if (max < min) die("range must have min <= max");

  return (int64_t)((uint64_t)min + draw(ctx->t, (uint64_t)max - (uint64_t)min));
}

/*
 * Trial data
 */
struct trial {
  struct tape   *t;
  struct result *r;
  struct stats  *s;

  const struct invar_property *prop;
  struct invar_config          cfg;

  struct printer pr;
};

typedef enum verdict (*trial_fn)(struct trial *);

/*
 * Isolate function in order to prevent predicates from crashing the runners.
 */
static void isolate(trial_fn fn, struct trial *tr) {

  struct result *r = tr->r;

  fflush(stdout);
  pid_t cpid = fork();

  if (cpid == 0) {
    r->v        = fn(tr);
    r->finished = true;
    exit(EXIT_SUCCESS);
  }

  if (cpid == -1) die("failed to fork process");

  int status;
  waitpid(cpid, &status, 0);

  r->signaled = WIFSIGNALED(status);
  r->code     = r->signaled ? WTERMSIG(status) : WEXITSTATUS(status);
}

static struct result execute(trial_fn fn, struct trial *tr) {

  struct result *r = tr->r;

  r->finished = false;
  r->v        = FAIL;

  if (tr->cfg.inprocess) {
    r->v        = fn(tr);
    r->finished = true;
  } else {
    isolate(fn, tr);
  }

  return *r;
}

static bool attempt(struct trial *tr) {
  const struct invar_property *prop = tr->prop;

  struct invar_context ctx = {.t = tr->t, .pr = tr->pr};

  // Set timeout if configured for property.
  if (tr->cfg.timeout) alarm(tr->cfg.timeout);

  bool ok = prop->predicate(&ctx);

  alarm(0);

  unwind(ctx.s);

  return ok;
}

/* Run predicate based on seed and iterations, returning on first failure for
 * potential shrinking. */
static enum verdict run(struct trial *tr) {

  struct tape  *t = tr->t;
  struct stats *s = tr->s;

  for (int i = 0, passed = 0; passed < tr->cfg.iterations; i++) {

    // Record iteration before execution for crash reporting.
    s->iter = i;
    tseed(t, mix(tr->cfg.seed, i));

    bool ok = attempt(tr);

    // If we discard too many trials, we give up on the property.
    if (t->overrun) {
      if (++s->skipped == tr->cfg.iterations) return SKIP;

      continue;
    }

    if (!ok) return FAIL;

    passed++;
  }

  return OK;
}

static enum verdict replay(struct trial *tr) {
  struct tape *t = tr->t;

  trewind(t);

  bool ok = attempt(tr);

  return t->overrun ? SKIP : ok;
}

// Replay tape and print `note` statements
static void exhibit(struct trial *tr) {
  tr->pr.print = true;
  tr->pr.count = 0;
  execute(replay, tr);
}

static int shortlexcmp(struct tape *a, struct tape *b) {
  if (a->len != b->len) return a->len > b->len ? 1 : -1;

  for (size_t i = 0; i < a->len; i++)
    if (a->w[i] != b->w[i]) return a->w[i] > b->w[i] ? 1 : -1;

  return 0;
}

// Loads candidate into shared memory and replays. Accept a candidate if the
// outcome matches. If accepted, copy the list in shared memory to our
// interesting buffer, since replay mode clamps all values.
static bool accept(struct trial *tr, struct tape *interesting,
                   struct result base) {
  struct tape *t = tr->t;

  if (shortlexcmp(t, interesting) >= 0) return false;

  bool accepted;
  if ((accepted = resultcmp(base, execute(replay, tr)))) {
    tcopy(interesting, t);
    interesting->len = t->off;
  }

  return accepted;
}

// Set `n` words to `w` starting from `i`, then test if it is accepted.
static bool fill(struct trial *tr, struct tape *interesting, struct result base,
                 size_t i, uint64_t w, size_t n) {
  struct tape *t = tr->t;

  tcopy(t, interesting);

  for (size_t j = i; j < i + n && j < t->len; j++) {
    t->w[j] = w;
  }

  return accept(tr, interesting, base);
}

// Remove `n` elements starting at `i`, then test if the candidate is accepted.
static bool cut(struct trial *tr, struct tape *interesting, struct result base,
                size_t i, size_t n) {
  struct tape *t = tr->t;

  tcopy(t, interesting);

  n = n > t->len - i ? t->len - i : n;

  memmove(t->w + i, t->w + i + n, (t->len - i - n) * sizeof(uint64_t));
  t->len -= n;

  return accept(tr, interesting, base);
}

// Attempt to delete chunks of 8, 4, 2, and 1 word(s), keeping the
// smallest failing tape in a local minima.
static bool delete(struct trial *tr, struct tape *interesting,
                   struct result base) {
  size_t len = interesting->len;

  // We only advance i on unsuccessful cuts so that we do not skip words that
  // were slid into the ith index after a successful cut.
  for (size_t block = 8; block > 0; block >>= 1) {
    for (size_t i = 0; i < interesting->len;) {
      if (!cut(tr, interesting, base, i, block)) i++;
    }
  }

  return len > interesting->len;
}

// Attempt to zero chunks of 8, 4, 2, and 1 word(s).
static bool zero(struct trial *tr, struct tape *interesting,
                 struct result base) {
  bool zeroed = false;

  for (size_t block = 8; block > 0; block >>= 1) {
    for (size_t i = 0; i < interesting->len; i++) {
      zeroed |= fill(tr, interesting, base, i, 0, block);
    }
  }

  return zeroed;
}

// Attempt to reduce words via a binary search which finds the smallest failing
// word in a local minima.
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

      if (fill(tr, interesting, base, i, mid, 1)) {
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

  size_t size = tsize(t->len);

  struct tape *interesting = malloc(size);

  if (!interesting) die("failed to allocate interesting buffer");
  interesting->cap = t->len;
  tcopy(interesting, t);

  bool shrunk;
  do {
    shrunk = delete(tr, interesting, base);
    shrunk |= zero(tr, interesting, base);
    shrunk |= reduce(tr, interesting, base);
  } while (shrunk);

  tcopy(t, interesting);

  free(interesting);
}

/* Resolve our effective config for our properties */
static struct invar_config cfgresolve(struct invar_config          c,
                                      const struct invar_property *p) {

  struct invar_config cfg = overlay(c, p->cfg);

  // If the property didn't have a seed, make sure we xor in a hash of the
  // property name in order to make sure each property has a different base
  // seed (and using the property name means we don't have to rely on ordering
  // in the specification file)
  if (!p->cfg.seed) cfg.seed ^= hash(p->name);

  return cfg;
}

/* Byte offset of the tape in the shared region: the result's size rounded up
 * to the tape's alignment. */
constexpr size_t TAPE_OFFSET =
    (sizeof(struct shared) + alignof(struct tape) - 1) / alignof(struct tape) *
    alignof(struct tape);

static void *shmtape(void *shm) { return ((char *)shm + TAPE_OFFSET); }

static size_t shmsize(size_t capacity) { return TAPE_OFFSET + tsize(capacity); }

/* Initialize shared memory region and align pointers properly */
static void *shminit(size_t capacity) {

  // Map shared memory.
  char *shm = mmap(NULL, shmsize(capacity), PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);

  if (shm == MAP_FAILED) die("failed to map shared memory region");

  return shm;
}

static void shmfree(void *shm, size_t capacity) {
  if (munmap(shm, shmsize(capacity)))
    die("failed to unmap shared memory region");
}

static bool isflaky(struct trial *tr, struct result base) {
  struct tape *t = tr->t;

  bool flaky = false;

  for (int i = 0; i < tr->cfg.replays && !flaky; i++) {
    struct result a = execute(replay, tr);

    // A deterministic replay should have the same base output and the same
    // amount of words consumed.
    flaky = !resultcmp(base, a) || t->off != t->len;
  }

  return flaky;
}

/*
 * Check a property and return a verdict.
 */
static enum verdict check(struct invar_config          c,
                          const struct invar_property *prop) {
  struct invar_config cfg = cfgresolve(c, prop);
  struct shared      *shm = shminit(cfg.capacity);

  struct trial tr = {
      .prop = prop,
      .r    = &shm->r,
      .s    = &shm->s,
      .t    = shmtape(shm),

      .cfg = cfg,
  };

  tinit(tr.t, cfg.capacity);

  struct result base = execute(run, &tr);

  bool flaky = false;
  if (base.v == FAIL) {
    flaky = isflaky(&tr, base);

    // If we don't have replays, we don't shrink since we cannot verify if the
    // predicate is flaky.
    if (!flaky && cfg.replays > 0) shrink(&tr, base);
  }

  result_print(prop, cfg, &base, tr.s, flaky);

  if (base.v == FAIL && !flaky) exhibit(&tr);

  shmfree(shm, cfg.capacity);

  return base.v;
}

/*
 * Verify a specification.
 */
static int verify(const struct invar_specification *spec,
                  struct invar_config               env) {

  int ac[3] = {0};

  // Calculate effective config based on the following precedence:
  // prop -> defaults
  const struct invar_config defaults = {
      .seed       = getseed(),
      .iterations = PROP_DEFAULT_ITER,
      .replays    = PROP_DEFAULT_REPLAYS,
      .capacity   = TAPE_DEFAULT_CAP,
  };

  struct invar_config c = overlay(defaults, env);

  printf("Verifying '%s' specification with seed 0x%016" PRIx64 "\n",
         spec->name, c.seed);

  for (const struct invar_property *prop = spec->props; prop->predicate != NULL;
       prop++)
    ac[check(c, prop)]++;

  result_print_summary(ac);

  return ac[FAIL] || ac[SKIP];
}

[[gnu::format(printf, 4, 5)]] [[noreturn]]
static void usage(FILE *stream, const char *cmd, int code, const char *fmt,
                  ...) {

  if (fmt) {
    va_list args;
    va_start(args, fmt);

    fprintf(stream, "[ERR] ");
    vfprintf(stream, fmt, args);
    fputc('\n', stream);

    va_end(args);
  }

  fprintf(stream,
          "Usage: %s [OPTIONS]\n"
          "  -h | --help                 display this message\n"
          "\n"
          "  -s | --seed <num>           set seed for specification\n"
          "  -i | --iterations <num>     set iterations for specification\n"
          "\n"
          "       --no-fork              do not run in a child process\n",
          cmd);

  exit(code);
}

static bool parse_u64(const char *str, uint64_t *out, uintmax_t max, int base) {
  if (str == NULL || str[0] == '\0' || strchr(str, '-') != NULL) return false;

  char *endptr = NULL;
  errno        = 0;
  uintmax_t n  = strtoumax(str, &endptr, base);

  if (errno == ERANGE || *endptr != '\0' || n > max) return false;

  *out = n;
  return true;
}

int invar_entry(const struct invar_specification *spec, int argc,
                char *argv[]) {

  const char *colorenv = getenv("NO_COLOR");
  if (colorenv && colorenv[0] != '\0')
    color = false;
  else
    color = isatty(STDOUT_FILENO);

  struct invar_config env = {0};

  int opt;
  int nofork = 0;

  struct option long_options[] = {
      {"seed", required_argument, NULL, 's'},
      {"iterations", required_argument, NULL, 'i'},
      {"no-fork", no_argument, &nofork, 1},
      {"help", no_argument, NULL, 'h'},
      {NULL, 0, NULL, 0},
  };

  int option_index = 0;
  while ((opt = getopt_long(argc, argv, "hs:i:", long_options,
                            &option_index)) != -1) {
    switch (opt) {
    case 0:
      break;
    case 'h':
      usage(stdout, argv[0], 0, NULL);
    case 's':
      if (!parse_u64(optarg, &env.seed, UINT64_MAX, 0))
        usage(stderr, argv[0], 2, "invalid seed: %s", optarg);
      break;
    case 'i':
      uint64_t n = 0;
      if (!parse_u64(optarg, &n, INT_MAX, 10))
        usage(stderr, argv[0], 2, "invalid iteration count: %s", optarg);
      else
        env.iterations = n;
      break;
    case '?':
      usage(stderr, argv[0], 2, NULL);
    default:
      abort();
    }
  }

  if (optind < argc)
    usage(stderr, argv[0], 2, "unexpected argument: %s", argv[optind]);

  env.inprocess = nofork;

  return verify(spec, env);
}
