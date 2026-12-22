#define _POSIX_C_SOURCE 200809L
#include "scuzz_rt.h"
#include "net_transport.h"
#include "rt_locale.h"
#include "rt_util.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <regex.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <locale.h>

static _Atomic int g_runtime_signal;
static int g_runtime_signals_armed;
#ifndef __EMSCRIPTEN__
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "interrupt flag must be lock-free");
#endif
#if defined(__APPLE__)
#include <xlocale.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#endif

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SZ_ASAN 1
#endif
#endif
#ifdef __SANITIZE_ADDRESS__
#define SZ_ASAN 1
#endif
#ifdef SZ_ASAN
void *__asan_region_is_poisoned(void *beg, size_t size);
#endif

static SzEither *either_left_drop(SzError *err) {
  SzEither *e = sz_either_left(err);
  sz_release(err);
  return e;
}

static SzEither *either_right_drop(void *value) {
  SzEither *e = sz_either_right(value);
  sz_release(value);
  return e;
}

static SzIo *attempt_drop(SzIo *inner) {
  SzIo *io = sz_io_attempt(inner);
  sz_release(inner);
  return io;
}

/* --- panic / alloc ------------------------------------------------------- */

/* Header before every user pointer: [size_t nbytes][SzRcHdr][user].
 * RC objects set SZ_RC_MAGIC. Other sz_alloc objects set SZ_ALLOC_MAGIC so
 * sz_retain / sz_release can read the header without leaving the block. */
#define SZ_ALLOC_MAGIC 0x535A414Cu /* 'SZAL' */
#define SZ_RC_MAGIC 0x535A5243u    /* 'SZRC' */
#define SZ_RC_TOMB 0x535A544Du     /* 'SZTM' */
/* Pinned rc: an interned literal that retain and release never touch. */
#define SZ_RC_PINNED UINT32_MAX

typedef struct SzRcHdr {
  uint32_t magic;
  uint32_t rc;
  uint32_t kind;
  uint32_t pad;
  struct SzRcHdr *prev;
  struct SzRcHdr *next;
} SzRcHdr;

static SzRcHdr *g_live = NULL;
static int g_in_panic = 0;
static char g_panic_dump[1024];
enum { SZ_LIVE_DUMP_ROWS = 32, SZ_LIVE_PANIC_ROWS = 64 };
enum { SZ_PANIC_SRC_INLINE = 1024 };
static const char *g_panic_src[SZ_PANIC_SRC_INLINE];
static const char **g_panic_src_ptr = g_panic_src;
static size_t g_panic_src_cap = SZ_PANIC_SRC_INLINE;
static size_t g_panic_src_n = 0;

static const char *panic_src_top(void) {
  return g_panic_src_n > 0 ? g_panic_src_ptr[g_panic_src_n - 1] : NULL;
}

static size_t hdr_bytes(const SzRcHdr *h) { return *(((size_t *)h) - 1); }

static void live_link(SzRcHdr *h) {
  h->prev = NULL;
  h->next = g_live;
  if (g_live)
    g_live->prev = h;
  g_live = h;
}

static void live_unlink(SzRcHdr *h) {
  if (h->prev)
    h->prev->next = h->next;
  else if (g_live == h)
    g_live = h->next;
  if (h->next)
    h->next->prev = h->prev;
  h->prev = NULL;
  h->next = NULL;
}

static SzRcHdr *sz_rc_hdr(const void *ptr) {
  return ((SzRcHdr *)ptr) - 1;
}

static int sz_hdr_readable(const void *ptr) {
#ifdef SZ_ASAN
  SzRcHdr *h = sz_rc_hdr(ptr);
  if (__asan_region_is_poisoned((void *)h, sizeof(*h)))
    return 0;
#else
  (void)ptr;
#endif
  return 1;
}

static int sz_is_rc(const void *ptr) {
  uintptr_t p = (uintptr_t)ptr;
  /* Small integers are not RC. Do not load a header. */
  if (p < 4096 || (p & 7) != 0)
    return 0;
  if (!sz_hdr_readable(ptr))
    return 0;
  return sz_rc_hdr(ptr)->magic == SZ_RC_MAGIC;
}

static int sz_is_alloc(const void *ptr) {
  uintptr_t p = (uintptr_t)ptr;
  if (p < 4096 || (p & 7) != 0)
    return 0;
  if (!sz_hdr_readable(ptr))
    return 0;
  return sz_rc_hdr(ptr)->magic == SZ_ALLOC_MAGIC;
}

static size_t g_live_bytes = 0;
static size_t g_live_count = 0;
/* Interned literals stay pinned for the process. Leak oracles skip them. */
static size_t g_lit_bytes = 0;
static size_t g_lit_count = 0;
static size_t g_peak_bytes = 0;
static size_t g_mark_bytes = 0;
static size_t g_mark_count = 0;
static size_t g_kind_bytes[SZ_RC_KIND_COUNT];
static size_t g_kind_count[SZ_RC_KIND_COUNT];
static const char *k_kind_names[SZ_RC_KIND_COUNT] = {
    "raw",      "string", "list",     "adt",      "box",  "map",
    "io",       "stream", "resource", "error",    "ref",  "queue",
    "deferred", "either", "pair", "builder", "netsock", "view", "float-box", "image"};

static uint32_t kind_idx(uint32_t kind) {
  return kind < SZ_RC_KIND_COUNT ? kind : (uint32_t)SZ_RC_RAW;
}

static void kind_add(uint32_t kind, size_t n) {
  uint32_t i = kind_idx(kind);
  g_kind_bytes[i] += n;
  g_kind_count[i] += 1;
}

static void kind_sub(uint32_t kind, size_t n) {
  uint32_t i = kind_idx(kind);
  if (g_kind_count[i] > 0)
    g_kind_count[i] -= 1;
  if (g_kind_bytes[i] >= n)
    g_kind_bytes[i] -= n;
  else
    g_kind_bytes[i] = 0;
}

static void heap_append(char *buf, size_t cap, size_t *n, const char *fmt, ...) {
  va_list ap;
  int w;
  if (!buf || cap == 0 || *n >= cap)
    return;
  va_start(ap, fmt);
  w = vsnprintf(buf + *n, cap - *n, fmt, ap);
  va_end(ap);
  if (w < 0)
    return;
  if ((size_t)w >= cap - *n)
    *n = cap - 1;
  else
    *n += (size_t)w;
}

static void *alloc_block(size_t size, int zero, uint32_t magic, uint32_t kind) {
  size_t *raw;
  SzRcHdr *h;
  if (zero)
    raw = (size_t *)calloc(1, sizeof(size_t) + sizeof(SzRcHdr) + size);
  else
    raw = (size_t *)malloc(sizeof(size_t) + sizeof(SzRcHdr) + size);
  if (!raw)
    sz_panic("out of memory");
  *raw = size;
  h = (SzRcHdr *)(raw + 1);
  h->magic = magic;
  h->rc = (magic == SZ_RC_MAGIC) ? 1 : 0;
  h->kind = kind;
  h->pad = 0;
  h->prev = NULL;
  h->next = NULL;
  live_link(h);
  g_live_bytes += size;
  g_live_count += 1;
  kind_add(kind, size);
  if (g_live_bytes > g_peak_bytes)
    g_peak_bytes = g_live_bytes;
  return (void *)(h + 1);
}

static const char *panic_dump_path(void) {
  const char *e;
  if (g_panic_dump[0])
    return g_panic_dump;
  e = getenv("SCUZZ_PANIC_DUMP");
  if (e && e[0])
    return e;
  return NULL;
}

void sz_alloc_set_panic_dump(const char *path) {
  if (!path || !path[0]) {
    g_panic_dump[0] = '\0';
    return;
  }
  snprintf(g_panic_dump, sizeof g_panic_dump, "%s", path);
}

const char *sz_alloc_panic_dump_path(void) { return panic_dump_path(); }

void sz_alloc_walk(void (*fn)(void *ptr, uint32_t kind, size_t bytes, uint32_t rc,
                              void *ctx),
                   void *ctx) {
  SzRcHdr *h;
  if (!fn)
    return;
  for (h = g_live; h; h = h->next)
    fn((void *)(h + 1), h->kind, hdr_bytes(h), h->rc, ctx);
}

int sz_alloc_format_live(char *buf, size_t cap, int max_rows) {
  SzRcHdr *h;
  size_t n = 0;
  int shown = 0;
  int extra = 0;
  if (!buf || cap == 0)
    return 0;
  buf[0] = '\0';
  for (h = g_live; h; h = h->next) {
    if (max_rows >= 0 && shown >= max_rows) {
      extra += 1;
      continue;
    }
    heap_append(buf, cap, &n, "%s rc=%u bytes=%zu\n",
                sz_alloc_kind_name(h->kind), h->rc, hdr_bytes(h));
    shown += 1;
  }
  if (extra > 0)
    heap_append(buf, cap, &n, "truncated=%d\n", extra);
  return (int)n;
}

int sz_alloc_format_panic(char *buf, size_t cap, const char *msg) {
  size_t n = 0;
  char heap[1536];
  char live[4096];
  const char *loc;
  if (!buf || cap == 0)
    return 0;
  buf[0] = '\0';
  loc = panic_src_top();
  if (loc && loc[0])
    heap_append(buf, cap, &n, "scuzz panic: %s: %s\n", loc, msg ? msg : "(null)");
  else
    heap_append(buf, cap, &n, "scuzz panic: %s\n", msg ? msg : "(null)");
  sz_alloc_format_heap(heap, sizeof heap, 0);
  heap_append(buf, cap, &n, "[heap]\n%s", heap);
  sz_alloc_format_live(live, sizeof live, SZ_LIVE_PANIC_ROWS);
  heap_append(buf, cap, &n, "[live]\n%s", live);
  return (int)n;
}

typedef struct CoverageHit {
  struct CoverageHit *next;
  struct CoverageHit *text_next;
  const char *loc;
  char *text;
} CoverageHit;

enum { COVERAGE_BUCKETS = 4096 };
static CoverageHit *coverage_hits[COVERAGE_BUCKETS];
static CoverageHit *coverage_text_hits[COVERAGE_BUCKETS];
static char *coverage_path;
static FILE *coverage_file;
static int coverage_probed;
static int coverage_off;
static int coverage_own_off;

static void coverage_close(void) {
  FILE *file = coverage_file;
  if (!file)
    return;
  coverage_file = NULL;
  if (fclose(file) != 0)
    sz_panic("coverage: cannot write output");
}

static void coverage_clear(void) {
  size_t i;
  coverage_close();
  for (i = 0; i < COVERAGE_BUCKETS; i++) {
    CoverageHit *hit = coverage_hits[i];
    while (hit) {
      CoverageHit *next = hit->next;
      free(hit->text);
      free(hit);
      hit = next;
    }
    coverage_hits[i] = NULL;
    coverage_text_hits[i] = NULL;
  }
  free(coverage_path);
  coverage_path = NULL;
}

/* Read SCUZZ_COVERAGE_DUMP once. Production sets it at exec. Tests call
 * sz_coverage_env_refresh after a setenv. */
static void coverage_probe(void) {
  const char *path;
  if (coverage_probed)
    return;
  coverage_probed = 1;
  path = getenv("SCUZZ_COVERAGE_DUMP");
  if (!path || !*path) {
    coverage_off = 1;
    return;
  }
  coverage_path = malloc(strlen(path) + 1);
  if (!coverage_path)
    sz_panic("coverage: out of memory");
  strcpy(coverage_path, path);
  atexit(coverage_clear);
}

void sz_coverage_env_refresh(void) {
  coverage_clear();
  coverage_probed = 0;
  coverage_off = 0;
}

void sz_coverage_own_off(void) { coverage_own_off = 1; }

static unsigned coverage_hash_text(const char *loc);

static int coverage_text_seen(const char *loc) {
  CoverageHit *hit;
  for (hit = coverage_text_hits[coverage_hash_text(loc)]; hit;
       hit = hit->text_next)
    if (strcmp(hit->text, loc) == 0)
      return 1;
  return 0;
}

static void coverage_remember(const char *loc, char *text, unsigned hash) {
  CoverageHit *hit = malloc(sizeof(*hit));
  if (!hit)
    sz_panic("coverage: out of memory");
  hit->loc = loc;
  hit->text = text;
  hit->text_next = NULL;
  if (text) {
    unsigned text_hash = coverage_hash_text(text);
    hit->text_next = coverage_text_hits[text_hash];
    coverage_text_hits[text_hash] = hit;
  }
  hit->next = coverage_hits[hash];
  coverage_hits[hash] = hit;
}

static unsigned coverage_hash_ptr(const char *loc) {
  return (unsigned)((uintptr_t)loc >> 4) % COVERAGE_BUCKETS;
}

/* FNV-1a. Evaluator keys are heap text, so they share a bucket by text. */
static unsigned coverage_hash_text(const char *loc) {
  unsigned h = 2166136261u;
  const unsigned char *p = (const unsigned char *)loc;
  while (*p) {
    h ^= *p++;
    h *= 16777619u;
  }
  return h % COVERAGE_BUCKETS;
}

static void coverage_write(const char *loc, const char *id, unsigned hash) {
  char *text;
  int written;
  if (!coverage_file) {
    coverage_file = fopen(coverage_path, "a");
    if (!coverage_file)
      sz_panic("coverage: cannot open output");
  }
  written = fprintf(coverage_file, "%s\n", loc);
  if (written < 0 || fflush(coverage_file) != 0)
    sz_panic("coverage: cannot write output");
  text = malloc(strlen(loc) + 1);
  if (!text)
    sz_panic("coverage: out of memory");
  strcpy(text, loc);
  coverage_remember(id, text, hash);
}

/* Compiled sites pass a stable literal. Repeat hits match the pointer. */
static void coverage_hit(const char *loc) {
  unsigned hash;
  CoverageHit *hit;
  coverage_probe();
  if (!coverage_path || !loc)
    return;
  hash = coverage_hash_ptr(loc);
  for (hit = coverage_hits[hash]; hit; hit = hit->next)
    if (hit->loc == loc)
      return;
  if (coverage_text_seen(loc)) {
    coverage_remember(loc, NULL, hash);
    return;
  }
  coverage_write(loc, loc, hash);
}

/* Evaluator keys reuse one buffer, then the caller frees it. Match the
 * text. Do not store that pointer. */
static void coverage_hit_text(const char *loc) {
  unsigned hash;
  coverage_probe();
  if (!coverage_path || !loc)
    return;
  hash = coverage_hash_text(loc);
  if (coverage_text_seen(loc))
    return;
  coverage_write(loc, NULL, hash);
}

void sz_coverage_hit(const char *loc) {
  if (coverage_off || coverage_own_off)
    return;
  coverage_hit(loc);
}

void sz_coverage_hit_key(const char *loc) { coverage_hit_text(loc); }

void sz_panic_push_src(const char *loc) {
  if (loc && loc[0] && !coverage_off && !coverage_own_off)
    coverage_hit(loc);
  if (!loc || !loc[0])
    loc = panic_src_top();
  if (g_panic_src_n == g_panic_src_cap) {
    size_t cap;
    const char **next;
    if (g_panic_src_cap > SIZE_MAX / (2 * sizeof(*next)))
      sz_panic("panic source stack out of memory");
    cap = g_panic_src_cap * 2;
    if (g_panic_src_ptr == g_panic_src) {
      next = malloc(cap * sizeof(*next));
      if (next)
        memcpy(next, g_panic_src, g_panic_src_n * sizeof(*next));
    } else {
      next = realloc(g_panic_src_ptr, cap * sizeof(*next));
    }
    if (!next)
      sz_panic("panic source stack out of memory");
    g_panic_src_ptr = next;
    g_panic_src_cap = cap;
  }
  g_panic_src_ptr[g_panic_src_n++] = loc;
}

void sz_panic_pop_src(void) {
  if (g_panic_src_n > 0)
    g_panic_src_n--;
}

static int g_panic_exit;

void sz_panic(const char *msg) {
  char report[8192];
  const char *path;
  FILE *f;
  if (g_in_panic)
    abort();
  g_in_panic = 1;
  sz_property_sometimes_flush();
  sz_timeline_varied_flush();
  sz_property_classify_flush();
  sz_timeline_claim_flush();
  sz_alloc_format_panic(report, sizeof report, msg);
  fputs(report, stderr);
  fflush(stderr);
  path = panic_dump_path();
  if (path) {
    f = fopen(path, "w");
    if (f) {
      fputs(report, f);
      fclose(f);
    }
  }
  sz_alloc_sweep();
  if (g_panic_exit)
    _exit(134);
  abort();
}

void sz_panic_exit(void) { g_panic_exit = 1; }

int64_t sz_int_div(int64_t a, int64_t b) {
  if (b == 0)
    sz_panic("division by zero");
  if (a == INT64_MIN && b == -1)
    return INT64_MIN;
  return a / b;
}

int64_t sz_int_rem(int64_t a, int64_t b) {
  if (b == 0)
    sz_panic("division by zero");
  if (a == INT64_MIN && b == -1)
    return 0;
  return a % b;
}

void *sz_alloc(size_t size) {
  return alloc_block(size, 0, SZ_ALLOC_MAGIC, SZ_RC_RAW);
}

void *sz_alloc_zero(size_t size) {
  return alloc_block(size, 1, SZ_ALLOC_MAGIC, SZ_RC_RAW);
}

static void (*g_view_drop)(void *);
static _Atomic(void (*)(void *)) g_image_drop;

void sz_rc_set_image_drop(void (*fn)(void *)) { atomic_store(&g_image_drop, fn); }

void sz_rc_set_view_drop(void (*fn)(void *)) { g_view_drop = fn; }

void sz_alloc_sweep(void) {
  while (g_live) {
    void *ptr = (void *)(g_live + 1);
    if (g_live->kind == SZ_RC_IMAGE) {
      void (*drop)(void *) = atomic_load(&g_image_drop);
      if (drop)
        drop(ptr);
    }
    sz_free(ptr);
  }
}

void sz_free(void *ptr) {
  SzRcHdr *h;
  size_t *raw;
  size_t n;
  if (!ptr)
    return;
  h = ((SzRcHdr *)ptr) - 1;
  raw = ((size_t *)h) - 1;
  n = *raw;
  live_unlink(h);
  kind_sub(h->kind, n);
  if (g_live_count > 0)
    g_live_count -= 1;
  if (g_live_bytes >= n)
    g_live_bytes -= n;
  else
    g_live_bytes = 0;
  free(raw);
}

/* Last RC release: drop live stats. Under TestRuntime, keep a tombstone for
 * pairing kinds so a second release fails. IO and stream nodes still free.
 * AddressSanitizer frees the block at once so leak detection does not see a
 * tombstone. A ring of recent pairing frees still fails a second release. */
static int pairing_kind(uint32_t kind) {
  return kind == SZ_RC_STRING || kind == SZ_RC_RESOURCE;
}

#ifdef SZ_ASAN
enum { SZ_TOMB_RING = 1024 };

typedef struct SzTombNote {
  uintptr_t ptr;
  uint32_t kind;
} SzTombNote;

static SzTombNote g_tomb_ring[SZ_TOMB_RING];
static unsigned g_tomb_i;

static void tomb_remember(void *ptr, uint32_t kind) {
  SzTombNote *s = &g_tomb_ring[g_tomb_i % SZ_TOMB_RING];
  g_tomb_i++;
  s->ptr = (uintptr_t)ptr;
  s->kind = kind;
}

static int tomb_take(void *ptr, uint32_t *kind) {
  unsigned i;
  uintptr_t p = (uintptr_t)ptr;
  for (i = 0; i < SZ_TOMB_RING; i++) {
    if (g_tomb_ring[i].ptr == p) {
      *kind = g_tomb_ring[i].kind;
      g_tomb_ring[i].ptr = 0;
      return 1;
    }
  }
  return 0;
}
#endif

#ifndef SZ_ASAN
enum { SZ_TOMB_KEEP = 1024 };

static size_t *g_tomb_keep[SZ_TOMB_KEEP];
static unsigned g_tomb_keep_n;

/* Keep 1024 string and resource headers. Free the oldest. */
static void tomb_keep(size_t *raw) {
  unsigned i = g_tomb_keep_n % SZ_TOMB_KEEP;
  if (g_tomb_keep_n >= SZ_TOMB_KEEP && g_tomb_keep[i])
    free(g_tomb_keep[i]);
  g_tomb_keep[i] = raw;
  g_tomb_keep_n++;
}
#endif

static void sz_rc_retire(void *ptr) {
  if (!ptr)
    return;
#ifdef SZ_ASAN
  {
    SzRcHdr *h = sz_rc_hdr(ptr);
    if (pairing_kind(h->kind) && sz_testrt_tomb_armed())
      tomb_remember(ptr, h->kind);
    sz_free(ptr);
  }
#else
  SzRcHdr *h = sz_rc_hdr(ptr);
  size_t *raw;
  size_t n;
  if (!pairing_kind(h->kind) || !sz_testrt_tomb_armed()) {
    sz_free(ptr);
    return;
  }
  raw = ((size_t *)h) - 1;
  n = *raw;
  live_unlink(h);
  kind_sub(h->kind, n);
  if (g_live_count > 0)
    g_live_count -= 1;
  if (g_live_bytes >= n)
    g_live_bytes -= n;
  else
    g_live_bytes = 0;
  h->magic = SZ_RC_TOMB;
  h->rc = 0;
  tomb_keep(raw);
#endif
}

void sz_alloc_stats(size_t *live_bytes, size_t *live_count) {
  if (live_bytes)
    *live_bytes = g_live_bytes - g_lit_bytes;
  if (live_count)
    *live_count = g_live_count - g_lit_count;
}

uint64_t sz_alloc_rc_sum(void) {
  uint64_t n = 0;
  SzRcHdr *h;
  for (h = g_live; h; h = h->next) {
    if (h->magic == SZ_RC_MAGIC && h->rc != SZ_RC_PINNED)
      n += h->rc;
  }
  return n;
}

void sz_alloc_kind_stats(uint32_t kind, size_t *bytes, size_t *count) {
  uint32_t i = kind_idx(kind);
  if (bytes)
    *bytes = g_kind_bytes[i];
  if (count)
    *count = g_kind_count[i];
}

const char *sz_alloc_kind_name(uint32_t kind) {
  return k_kind_names[kind_idx(kind)];
}

size_t sz_alloc_peak_bytes(void) { return g_peak_bytes; }

void sz_alloc_reset_stats(void) {
  g_peak_bytes = g_live_bytes;
}

void sz_alloc_mark(void) {
  g_mark_bytes = g_live_bytes;
  g_mark_count = g_live_count;
}

void sz_alloc_delta(int64_t *bytes, int64_t *count) {
  if (bytes)
    *bytes = (int64_t)g_live_bytes - (int64_t)g_mark_bytes;
  if (count)
    *count = (int64_t)g_live_count - (int64_t)g_mark_count;
}

int sz_alloc_format_heap(char *buf, size_t cap, int mark) {
  int64_t db = 0, dc = 0;
  size_t n = 0;
  int i;
  if (!buf || cap == 0)
    return 0;
  buf[0] = '\0';
  sz_alloc_delta(&db, &dc);
  heap_append(buf, cap, &n,
              "live_bytes=%zu\nlive_count=%zu\npeak_bytes=%zu\n"
              "delta_bytes=%lld\ndelta_count=%lld\n",
              g_live_bytes, g_live_count, g_peak_bytes, (long long)db,
              (long long)dc);
  for (i = 0; i < SZ_RC_KIND_COUNT; i++)
    heap_append(buf, cap, &n, "%s=%zu:%zu\n", k_kind_names[i],
                g_kind_count[i], g_kind_bytes[i]);
  if (mark)
    sz_alloc_mark();
  return (int)n;
}

static void delay_env_drop(void *env) {
  if (sz_is_rc(env))
    sz_release(env);
  else if (sz_is_alloc(env))
    sz_free(env);
}

void *sz_rc_alloc(size_t size, uint32_t kind) {
  return alloc_block(size, 0, SZ_RC_MAGIC, kind);
}

void sz_retain(void *ptr) {
  SzRcHdr *h;
  if (!sz_is_rc(ptr))
    return;
  h = sz_rc_hdr(ptr);
  if (h->rc == SZ_RC_PINNED)
    return;
  h->rc += 1;
}

uint32_t sz_rc_kind(const void *ptr) {
  if (!sz_is_rc(ptr))
    return SZ_RC_KIND_COUNT;
  return sz_rc_hdr(ptr)->kind;
}

uint32_t sz_alloc_kind_of(const void *ptr) {
  if (!sz_is_rc(ptr) && !sz_is_alloc(ptr))
    return SZ_RC_KIND_COUNT;
  return sz_rc_hdr(ptr)->kind;
}

uint32_t sz_rc_count(const void *ptr) {
  if (!sz_is_rc(ptr))
    return 0;
  return sz_rc_hdr(ptr)->rc;
}

void sz_release(void *ptr) {
  SzRcHdr *h;
  uint32_t kind;
  if (!sz_is_rc(ptr)) {
    uintptr_t p = (uintptr_t)ptr;
    if (sz_testrt_tomb_armed() && ptr && p >= 4096 && (p & 7) == 0 &&
        sz_hdr_readable(ptr) && sz_rc_hdr(ptr)->magic == SZ_RC_TOMB) {
      fprintf(stderr, "scuzz: unpaired release: double release (%s)\n",
              sz_alloc_kind_name(sz_rc_hdr(ptr)->kind));
      sz_panic("unpaired release: double release");
    }
#ifdef SZ_ASAN
    if (sz_testrt_tomb_armed() && ptr && p >= 4096 && (p & 7) == 0 &&
        !sz_hdr_readable(ptr)) {
      uint32_t kind = 0;
      if (tomb_take(ptr, &kind)) {
        fprintf(stderr, "scuzz: unpaired release: double release (%s)\n",
                sz_alloc_kind_name(kind));
        sz_panic("unpaired release: double release");
      }
    }
#endif
    return;
  }
  h = sz_rc_hdr(ptr);
  if (h->rc == SZ_RC_PINNED)
    return;
  if (h->rc > 1) {
    h->rc -= 1;
    return;
  }
  kind = h->kind;
  h->magic = 0;
  h->rc = 0;
  switch (kind) {
  case SZ_RC_STRING: {
    SzString *s = (SzString *)ptr;
    sz_free(s->data);
    s->data = NULL;
    break;
  }
  case SZ_RC_LIST: {
    SzList *xs = (SzList *)ptr;
    for (;;) {
      void *head = xs->head;
      SzList *tail = xs->tail;
      SzRcHdr *cell = sz_rc_hdr(xs);
      xs->head = NULL;
      xs->tail = NULL;
      cell->magic = 0;
      sz_rc_retire(xs);
      sz_release(head);
      if (!sz_is_rc(tail))
        return;
      if (sz_rc_hdr(tail)->rc > 1) {
        sz_release(tail);
        return;
      }
      xs = tail;
    }
  }
  case SZ_RC_ADT: {
    SzAdt *a = (SzAdt *)ptr;
    void *payload = a->payload;
    a->payload = NULL;
    sz_rc_retire(ptr);
    sz_release(payload);
    return;
  }
  case SZ_RC_MAP: {
    SzMap *m = (SzMap *)ptr;
    void *k = m->key;
    void *v = m->val;
    SzMap *l = m->left;
    SzMap *r = m->right;
    m->key = NULL;
    m->val = NULL;
    m->left = NULL;
    m->right = NULL;
    sz_rc_retire(ptr);
    sz_release(k);
    sz_release(v);
    sz_release(l);
    sz_release(r);
    return;
  }
  case SZ_RC_IO: {
    SzIo *io = (SzIo *)ptr;
    switch (io->tag) {
    case SZ_IO_FLATMAP:
      sz_release(io->as.flatmap.inner);
      sz_release(io->as.flatmap.env);
      io->as.flatmap.inner = NULL;
      io->as.flatmap.env = NULL;
      break;
    case SZ_IO_HANDLE_ERROR:
      sz_release(io->as.handle_error.inner);
      sz_release(io->as.handle_error.env);
      io->as.handle_error.inner = NULL;
      io->as.handle_error.env = NULL;
      break;
    case SZ_IO_ATTEMPT:
      sz_release(io->as.attempt_inner);
      io->as.attempt_inner = NULL;
      break;
    case SZ_IO_PRINTLN:
      sz_release(io->as.println);
      io->as.println = NULL;
      break;
    case SZ_IO_RACE:
      sz_release(io->as.race.left);
      sz_release(io->as.race.right);
      io->as.race.left = NULL;
      io->as.race.right = NULL;
      break;
    case SZ_IO_BOTH:
      sz_release(io->as.both.left);
      sz_release(io->as.both.right);
      io->as.both.left = NULL;
      io->as.both.right = NULL;
      break;
    case SZ_IO_ENSURE:
      sz_release(io->as.ensure.inner);
      sz_release(io->as.ensure.finalizer);
      io->as.ensure.inner = NULL;
      io->as.ensure.finalizer = NULL;
      break;
    case SZ_IO_TIMEOUT:
      sz_release(io->as.timeout.inner);
      io->as.timeout.inner = NULL;
      break;
    case SZ_IO_FOREVER:
    case SZ_IO_REPEAT_N:
    case SZ_IO_RETRY_N:
      sz_release(io->as.loop.inner);
      io->as.loop.inner = NULL;
      break;
    case SZ_IO_FORK:
      sz_release(io->as.fork_inner);
      io->as.fork_inner = NULL;
      break;
    case SZ_IO_QUEUE_TAKE:
      sz_release(io->as.queue_take);
      io->as.queue_take = NULL;
      break;
    case SZ_IO_DEFERRED_GET:
      sz_release(io->as.deferred_get);
      io->as.deferred_get = NULL;
      break;
    case SZ_IO_PURE:
      sz_release(io->as.pure_value);
      io->as.pure_value = NULL;
      break;
    case SZ_IO_FAIL:
      sz_error_free(io->as.fail);
      io->as.fail = NULL;
      break;
    case SZ_IO_DELAY:
      delay_env_drop(io->as.delay.env);
      io->as.delay.env = NULL;
      break;
    default:
      break;
    }
    break;
  }
  case SZ_RC_STREAM: {
    SzStream *st = (SzStream *)ptr;
    for (;;) {
      int tag = st->tag;
      void *left = st->left;
      void *right = st->right;
      void *env = st->env;
      SzRcHdr *cell = sz_rc_hdr(st);
      st->left = NULL;
      st->right = NULL;
      st->env = NULL;
      cell->magic = 0;
      sz_rc_retire(st);
      if (tag == SZ_ST_CONS || tag == SZ_ST_EVAL) {
        sz_release(left);
        if (!sz_is_rc(right))
          return;
        if (sz_rc_hdr(right)->rc > 1) {
          sz_release(right);
          return;
        }
        st = (SzStream *)right;
        continue;
      }
      sz_release(left);
      if (tag == SZ_ST_CONCAT || tag == SZ_ST_ZIP || tag == SZ_ST_INTERLEAVE ||
          tag == SZ_ST_INTERSPERSE || tag == SZ_ST_ZIPWITH ||
          tag == SZ_ST_ZIPALL || tag == SZ_ST_ORELSE)
        sz_release(right);
      /* TAKE/DROP/GROUPED/SLIDING/TAKERIGHT/DROPRIGHT store a count in env.
       * RANGE stores from in env and until in right. Those are not RC.
       * Filter, map, scan, and flatMap nodes store a capture. Function
       * pointers in right are not RC. */
      if (tag != SZ_ST_TAKE && tag != SZ_ST_DROP && tag != SZ_ST_GROUPED &&
          tag != SZ_ST_SLIDING && tag != SZ_ST_TAKERIGHT &&
          tag != SZ_ST_DROPRIGHT && tag != SZ_ST_RANGE)
        sz_release(env);
      return;
    }
  }
  case SZ_RC_RESOURCE: {
    SzLangResource *r = (SzLangResource *)ptr;
    void *env = r->release_env;
    SzIo *acq = r->acquire;
    r->release_env = NULL;
    r->acquire = NULL;
    sz_rc_retire(ptr);
    sz_release(env);
    sz_release(acq);
    return;
  }
  case SZ_RC_ERROR: {
    SzError *e = (SzError *)ptr;
    SzString *msg = e->message;
    void *payload = e->payload;
    e->message = NULL;
    e->payload = NULL;
    sz_rc_retire(ptr);
    sz_release(msg);
    sz_release(payload);
    return;
  }
  case SZ_RC_REF: {
    SzRef *r = (SzRef *)ptr;
    void *v = r->value;
    r->value = NULL;
    sz_rc_retire(ptr);
    sz_release(v);
    return;
  }
  case SZ_RC_QUEUE: {
    SzQueue *q = (SzQueue *)ptr;
    size_t i;
    if (q->waiters)
      sz_panic("sz_queue_free: waiters remain");
    for (i = 0; i < q->len; i++) {
      size_t idx = q->head + i;
      if (q->cap && idx >= q->cap)
        idx -= q->cap;
      sz_release(q->items[idx]);
    }
    sz_free(q->items);
    q->items = NULL;
    q->head = 0;
    q->len = 0;
    q->cap = 0;
    break;
  }
  case SZ_RC_DEFERRED: {
    SzDeferred *d = (SzDeferred *)ptr;
    int ok = d->completed && d->ok;
    int bad = d->completed && !d->ok;
    void *v = d->value;
    SzError *err = d->error;
    if (d->waiters)
      sz_panic("sz_deferred_free: waiters remain");
    d->value = NULL;
    d->error = NULL;
    sz_rc_retire(ptr);
    if (ok)
      sz_release(v);
    else if (bad)
      sz_error_free(err);
    return;
  }
  case SZ_RC_EITHER: {
    SzEither *e = (SzEither *)ptr;
    if (e->is_right) {
      void *v = e->as.right;
      e->as.right = NULL;
      sz_rc_retire(ptr);
      sz_release(v);
    } else {
      SzError *err = e->as.left;
      e->as.left = NULL;
      sz_rc_retire(ptr);
      sz_release(err);
    }
    return;
  }
  case SZ_RC_PAIR: {
    SzPair *p = (SzPair *)ptr;
    void *l = p->left;
    void *r = p->right;
    p->left = NULL;
    p->right = NULL;
    sz_rc_retire(ptr);
    sz_release(l);
    sz_release(r);
    return;
  }
  case SZ_RC_BOX:
  case SZ_RC_FLOAT_BOX:
    break;
  case SZ_RC_BUILDER: {
    SzBuilder *b = (SzBuilder *)ptr;
    sz_free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    break;
  }
  case SZ_RC_NETSOCK:
    sz_net_sock_on_free((SzNetSock *)ptr);
    break;
  case SZ_RC_IMAGE: {
    void (*drop)(void *) = atomic_load(&g_image_drop);
    if (drop)
      drop(ptr);
    break;
  }
  case SZ_RC_VIEW:
    if (g_view_drop)
      g_view_drop(ptr);
    break;
  default:
    break;
  }
  sz_rc_retire(ptr);
}

/* --- strings ------------------------------------------------------------- */

static uint32_t utf8_decode(const char *p, size_t left, size_t *used);

static SzString *string_alloc(size_t len) {
  SzString *s;
  if (len == SIZE_MAX)
    sz_panic("String too large");
  s = (SzString *)sz_rc_alloc(sizeof(SzString), SZ_RC_STRING);
  s->len = len;
  s->cap = len + 1;
  s->data = (char *)sz_alloc(s->cap);
  s->data[len] = '\0';
  s->cp_hint = 0;
  s->off_hint = 0;
  s->rejection = 0;
  return s;
}

static void string_measure(SzString *s) {
  size_t i;
  s->is_ascii = 1;
  s->ulen = 0;
  /* Count malformed bytes with the same walk as code-point access. */
  for (i = 0; i < s->len; ) {
    size_t used;
    if ((unsigned char)s->data[i] >= 0x80)
      s->is_ascii = 0;
    utf8_decode(s->data + i, s->len - i, &used);
    i += used;
    s->ulen++;
  }
}

SzString *sz_string_from_bytes(const char *bytes, size_t len) {
  SzString *s = string_alloc(len);
  if (len)
    memcpy(s->data, bytes, len);
  string_measure(s);
  return s;
}

SzString *sz_string_from_cstr(const char *cstr) {
  if (!cstr)
    sz_panic("sz_string_from_cstr(null)");
  return sz_string_from_bytes(cstr, strlen(cstr));
}

/* Interned string literals. Emitted code calls this for compile-time
 * literals only; runtime data goes through sz_string_from_cstr. The first
 * call builds the string and pins its rc, so later evaluations share one
 * allocation that retain and release never touch. Cache the static source
 * pointer before the content lookup. */
#define SZ_LIT_BUCKETS 4096
#define SZ_LIT_CACHE_SETS 4096
typedef struct SzLitEnt {
  struct SzLitEnt *next;
  SzString *s;
} SzLitEnt;
static SzLitEnt *g_lits[SZ_LIT_BUCKETS];
typedef struct SzLitCache {
  const char *source;
  SzString *value;
} SzLitCache;
typedef struct SzLitCacheSet {
  SzLitCache recent;
  SzLitCache prior;
} SzLitCacheSet;
static SzLitCacheSet g_lit_cache[SZ_LIT_CACHE_SETS];

static void lit_cache_put(SzLitCacheSet *set, const char *source,
                          SzString *value) {
  set->prior = set->recent;
  set->recent.source = source;
  set->recent.value = value;
}

void sz_string_lit_cache_clear(void) {
  memset(g_lit_cache, 0, sizeof g_lit_cache);
}

SzString *sz_string_lit(const char *cstr) {
  size_t len;
  size_t i;
  size_t cache_slot;
  uint32_t hash;
  SzLitEnt *e;
  SzString *s;
  SzLitCacheSet *cached;
  SzLitCache prior;
  if (!cstr)
    sz_panic("sz_string_lit(null)");
  cache_slot = (((uintptr_t)cstr >> 4) ^ ((uintptr_t)cstr >> 16)) &
               (SZ_LIT_CACHE_SETS - 1);
  cached = &g_lit_cache[cache_slot];
  if (cached->recent.source == cstr)
    return cached->recent.value;
  if (cached->prior.source == cstr) {
    prior = cached->recent;
    cached->recent = cached->prior;
    cached->prior = prior;
    return cached->recent.value;
  }
  len = strlen(cstr);
  hash = 5381;
  for (i = 0; i < len; i++)
    hash = hash * 33 + (unsigned char)cstr[i];
  hash %= SZ_LIT_BUCKETS;
  for (e = g_lits[hash]; e; e = e->next)
    if (e->s->len == len && !memcmp(e->s->data, cstr, len)) {
      lit_cache_put(cached, cstr, e->s);
      return e->s;
    }
  {
    size_t bytes0 = g_live_bytes;
    size_t count0 = g_live_count;
    s = sz_string_from_bytes(cstr, len);
    g_lit_bytes += g_live_bytes - bytes0;
    g_lit_count += g_live_count - count0;
  }
  sz_rc_hdr(s)->rc = SZ_RC_PINNED;
  e = (SzLitEnt *)malloc(sizeof(*e));
  if (!e)
    sz_panic("out of memory");
  e->s = s;
  e->next = g_lits[hash];
  g_lits[hash] = e;
  lit_cache_put(cached, cstr, s);
  return s;
}

const char *sz_string_cstr(const SzString *s) {
  return s && s->data ? s->data : "";
}

void sz_string_free(SzString *s) { sz_release(s); }

SzString *sz_string_concat(const SzString *a, const SzString *b) {
  size_t al = a && a->data ? a->len : 0;
  size_t bl = b && b->data ? b->len : 0;
  SzString *out;
  if (bl > SIZE_MAX - al)
    sz_panic("Str.concat too large");
  out = string_alloc(al + bl);
  if (al)
    memcpy(out->data, a->data, al);
  if (bl)
    memcpy(out->data + al, b->data, bl);
  if ((!al || a->is_ascii) && (!bl || b->is_ascii)) {
    out->is_ascii = 1;
    out->ulen = (int64_t)(al + bl);
  } else {
    /* A split UTF-8 sequence can join at the boundary. */
    string_measure(out);
  }
  return out;
}

static int string_bytes_inside(const SzString *host, const char *p) {
  uintptr_t hp;
  uintptr_t pp;
  if (!host || !host->data || !p || host->cap == 0)
    return 0;
  hp = (uintptr_t)host->data;
  pp = (uintptr_t)p;
  return pp >= hp && pp < hp + host->cap;
}

static size_t string_fit_cap(size_t cap, size_t need) {
  if (cap < 64)
    cap = 64;
  while (cap < need) {
    if (cap > SIZE_MAX / 2)
      sz_panic("Str.concat too large");
    cap *= 2;
  }
  return cap;
}

static void string_set_join(SzString *s, size_t nlen, int ascii) {
  s->len = nlen;
  s->data[nlen] = '\0';
  s->cp_hint = 0;
  s->off_hint = 0;
  s->rejection = 0;
  if (ascii) {
    s->is_ascii = 1;
    s->ulen = (int64_t)nlen;
  } else
    string_measure(s);
}

/* Consume `a`. A unique `a` grows in place. A shared or pinned `a` is copied. */
SzString *sz_string_concat_take(SzString *a, const SzString *b) {
  size_t al = a && a->data ? a->len : 0;
  size_t bl = b && b->data ? b->len : 0;
  size_t need;
  int ascii;
  int unique;
  SzString *out;
  if (bl > SIZE_MAX - al)
    sz_panic("Str.concat too large");
  need = al + bl + 1;
  ascii = (!al || (a && a->is_ascii)) && (!bl || (b && b->is_ascii));
  unique = a && sz_rc_count(a) == 1 && a->data && a != b &&
           !string_bytes_inside(a, b && b->data ? b->data : NULL);
  if (unique && a->cap >= need) {
    if (bl)
      memcpy(a->data + al, b->data, bl);
    string_set_join(a, al + bl, ascii);
    return a;
  }
  if (unique) {
    size_t cap = string_fit_cap(a->cap ? a->cap : al + 1, need);
    char *d = (char *)sz_alloc(cap);
    if (al)
      memcpy(d, a->data, al);
    if (bl)
      memcpy(d + al, b->data, bl);
    sz_free(a->data);
    a->data = d;
    a->cap = cap;
    string_set_join(a, al + bl, ascii);
    return a;
  }
  out = sz_string_concat(a, b);
  sz_release(a);
  return out;
}

static void builder_append_bytes(SzBuilder *b, const char *p, size_t n) {
  size_t cap;
  char *d;
  if (!b || n == 0)
    return;
  if (n > SIZE_MAX - b->len)
    sz_panic("Builder.append too large");
  if (b->len + n <= b->cap) {
    memcpy(b->data + b->len, p, n);
    b->len += n;
    return;
  }
  cap = b->cap ? b->cap : 64;
  while (cap < b->len + n) {
    if (cap > SIZE_MAX / 2)
      sz_panic("Builder.append too large");
    cap *= 2;
  }
  d = (char *)sz_alloc(cap);
  if (b->len)
    memcpy(d, b->data, b->len);
  sz_free(b->data);
  b->data = d;
  b->cap = cap;
  memcpy(b->data + b->len, p, n);
  b->len += n;
}

static SzBuilder *builder_clone(const SzBuilder *b) {
  SzBuilder *c = sz_builder_new();
  if (b && b->len)
    builder_append_bytes(c, b->data, b->len);
  return c;
}

SzBuilder *sz_builder_new(void) {
  SzBuilder *b = (SzBuilder *)sz_rc_alloc(sizeof(SzBuilder), SZ_RC_BUILDER);
  b->data = NULL;
  b->len = 0;
  b->cap = 0;
  return b;
}

SzBuilder *sz_builder_append(SzBuilder *b, const SzString *s) {
  size_t n = s && s->data ? s->len : 0;
  const char *p = s && s->data ? s->data : "";
  if (!b)
    b = sz_builder_new();
  if (sz_is_rc(b) && sz_rc_hdr(b)->rc == 1) {
    builder_append_bytes(b, p, n);
    sz_retain(b);
    return b;
  }
  {
    SzBuilder *c = builder_clone(b);
    builder_append_bytes(c, p, n);
    return c;
  }
}

SzString *sz_builder_result(const SzBuilder *b) {
  if (!b || !b->data || b->len == 0)
    return sz_string_from_cstr("");
  return sz_string_from_bytes(b->data, b->len);
}

void sz_builder_free(SzBuilder *b) { sz_release(b); }

int64_t sz_oracle_sum_to(int64_t n) {
  if (n <= 0)
    return 0;
  if (n % 2 == 0)
    return (n / 2) * (n + 1);
  return n * ((n + 1) / 2);
}

int64_t sz_string_len(const SzString *s) {
  return s ? (int64_t)s->len : 0;
}

SzString *sz_string_slice(const SzString *s, int64_t start, int64_t end) {
  int64_t len = sz_string_len(s);
  if (start < 0)
    start = 0;
  if (end > len)
    end = len;
  if (start > end)
    start = end;
  size_t n = (size_t)(end - start);
  if (!s || !s->data || n == 0)
    return sz_string_from_cstr("");
  return sz_string_from_bytes(s->data + start, n);
}

int sz_string_eq(const SzString *a, const SzString *b) {
  if (a == b)
    return 1;
  if (!a || !b)
    return 0;
  if (a->len != b->len)
    return 0;
  return memcmp(a->data, b->data, a->len) == 0;
}

int64_t sz_string_char_at(const SzString *s, int64_t index) {
  if (!s || index < 0 || (size_t)index >= s->len)
    return -1;
  return (unsigned char)s->data[index];
}

SzString *sz_string_from_int(int64_t n) {
  char buf[32];
  snprintf(buf, sizeof(buf), "%lld", (long long)n);
  return sz_string_from_cstr(buf);
}

SzString *sz_string_from_bool(int64_t b) {
  return sz_string_from_cstr(b ? "true" : "false");
}

SzString *sz_string_from_float(double x) {
  char buf[512];
  char *dot;
  char *end;
  int n;
  locale_t loc;
  if (x != x) {
    return sz_string_from_cstr("NaN");
  }
  loc = rt_c_locale();
  if (!loc)
    sz_panic("Str.fromFloat: C locale");
#ifdef __APPLE__
  n = snprintf_l(buf, sizeof(buf), loc, "%.6f", x);
#else
  {
    locale_t old = uselocale(loc);
    n = snprintf(buf, sizeof(buf), "%.6f", x);
    uselocale(old);
  }
#endif
  if (n < 0 || (size_t)n >= sizeof(buf))
    sz_panic("Str.fromFloat overflow");
  dot = strchr(buf, '.');
  if (dot) {
    end = buf + strlen(buf);
    while (end > dot + 2 && end[-1] == '0') {
      end--;
      *end = '\0';
    }
  }
  return sz_string_from_cstr(buf);
}

static double float_bits(int64_t bits) {
  double x = 0.0;
  memcpy(&x, &bits, sizeof x);
  return x;
}

static int64_t float_to_bits(double x) {
  int64_t bits = 0;
  memcpy(&bits, &x, sizeof bits);
  return bits;
}

int64_t sz_float_abs(int64_t bits) {
  return float_to_bits(fabs(float_bits(bits)));
}

int64_t sz_float_min(int64_t a, int64_t b) {
  double x = float_bits(a);
  double y = float_bits(b);
  if (x != x)
    return a;
  if (y != y)
    return b;
  return x < y ? a : b;
}

int64_t sz_float_max(int64_t a, int64_t b) {
  double x = float_bits(a);
  double y = float_bits(b);
  if (x != x)
    return a;
  if (y != y)
    return b;
  return x > y ? a : b;
}

int64_t sz_float_round(int64_t bits) {
  double x = float_bits(bits);
  double r;
  if (x != x)
    return 0;
  r = x >= 0.0 ? x + 0.5 : x - 0.5;
  if (r >= 9223372036854775807.0)
    return INT64_MAX;
  if (r <= -9223372036854775808.0)
    return INT64_MIN;
  return (int64_t)r;
}

SzString *sz_float_to_str(int64_t bits) {
  return sz_string_from_float(float_bits(bits));
}

static int float_text_ok(const char *s, size_t n) {
  size_t i = 0;
  int digits = 0;
  if (!s || n == 0)
    return 0;
  if (s[i] == '+' || s[i] == '-')
    i++;
  while (i < n && s[i] >= '0' && s[i] <= '9') {
    digits = 1;
    i++;
  }
  if (i < n && s[i] == '.') {
    i++;
    while (i < n && s[i] >= '0' && s[i] <= '9') {
      digits = 1;
      i++;
    }
  }
  if (!digits)
    return 0;
  if (i < n && (s[i] == 'e' || s[i] == 'E')) {
    i++;
    if (i < n && (s[i] == '+' || s[i] == '-'))
      i++;
    if (i >= n || s[i] < '0' || s[i] > '9')
      return 0;
    while (i < n && s[i] >= '0' && s[i] <= '9')
      i++;
  }
  return i == n;
}

static SzAdt *float_parse_err(void) {
  SzString *error = sz_string_from_cstr("Float.parse: invalid float");
  SzAdt *result = sz_adt_new(0, error);
  sz_release(error);
  return result;
}

SzAdt *sz_float_parse(const SzString *s) {
  locale_t loc;
  char *end = NULL;
  double x;
  void *payload;
  SzAdt *result;
  if (!s || !float_text_ok(s->data, s->len))
    return float_parse_err();
  loc = rt_c_locale();
  if (!loc)
    return float_parse_err();
#ifdef __APPLE__
  x = strtod_l(s->data, &end, loc);
#else
  {
    locale_t old = uselocale(loc);
    x = strtod(s->data, &end);
    uselocale(old);
  }
#endif
  if (!end || end != s->data + s->len || !isfinite(x))
    return float_parse_err();
  payload = sz_box_float_bits(float_to_bits(x));
  result = sz_adt_new(1, payload);
  sz_release(payload);
  return result;
}

SzString *sz_float_format(int64_t bits, int64_t decimals) {
  char buf[512];
  char spec[8];
  int n;
  locale_t loc;
  double x = float_bits(bits);
  if (decimals < 0 || decimals > 6)
    return sz_string_from_cstr("");
  if (x != x)
    return sz_string_from_cstr("NaN");
  loc = rt_c_locale();
  if (!loc)
    sz_panic("Float.format: C locale");
  n = snprintf(spec, sizeof spec, "%%.%df", (int)decimals);
  if (n < 0 || (size_t)n >= sizeof spec)
    return sz_string_from_cstr("");
#ifdef __APPLE__
  n = snprintf_l(buf, sizeof buf, loc, spec, x);
#else
  {
    locale_t old = uselocale(loc);
    n = snprintf(buf, sizeof buf, spec, x);
    uselocale(old);
  }
#endif
  if (n < 0 || (size_t)n >= sizeof buf)
    return sz_string_from_cstr("");
  return sz_string_from_cstr(buf);
}

int64_t sz_string_index_of(const SzString *s, const SzString *needle) {
  if (!s || !needle)
    return -1;
  if (needle->len == 0)
    return 0;
  if (needle->len > s->len)
    return -1;
  for (size_t i = 0; i + needle->len <= s->len; i++) {
    if (memcmp(s->data + i, needle->data, needle->len) == 0)
      return (int64_t)i;
  }
  return -1;
}

int64_t sz_string_last_index_of(const SzString *s, const SzString *needle) {
  size_t max;
  if (!s || !needle)
    return -1;
  if (needle->len == 0)
    return sz_string_len(s);
  if (needle->len > s->len)
    return -1;
  max = s->len - needle->len;
  for (size_t i = max + 1; i > 0; i--) {
    size_t at = i - 1;
    if (memcmp(s->data + at, needle->data, needle->len) == 0)
      return (int64_t)at;
  }
  return -1;
}

SzString *sz_string_take(const SzString *s, int64_t n) {
  if (n <= 0)
    return sz_string_from_cstr("");
  return sz_string_slice(s, 0, n);
}

SzString *sz_string_drop(const SzString *s, int64_t n) {
  int64_t len = sz_string_len(s);
  if (n <= 0)
    return sz_string_slice(s, 0, len);
  return sz_string_slice(s, n, len);
}

SzString *sz_string_take_right(const SzString *s, int64_t n) {
  int64_t len = sz_string_len(s);
  if (n <= 0)
    return sz_string_from_cstr("");
  if (n >= len)
    return sz_string_slice(s, 0, len);
  return sz_string_slice(s, len - n, len);
}

SzString *sz_string_drop_right(const SzString *s, int64_t n) {
  int64_t len = sz_string_len(s);
  if (n <= 0)
    return sz_string_slice(s, 0, len);
  if (n >= len)
    return sz_string_from_cstr("");
  return sz_string_slice(s, 0, len - n);
}

SzString *sz_string_reverse(const SzString *s) {
  size_t n = s && s->data ? s->len : 0;
  const char *src = s && s->data ? s->data : "";
  char *buf;
  size_t i;
  SzString *out;
  buf = (char *)sz_alloc(n + 1);
  for (i = 0; i < n; i++)
    buf[i] = src[n - 1 - i];
  buf[n] = '\0';
  out = sz_string_from_bytes(buf, n);
  sz_free(buf);
  return out;
}

/* --- UTF-8 code-point views (the language `Str.*` ops) --------------------- */
/* Byte ops above stay for internal buffers (HTTP, sockets, JSON). An ASCII
 * string takes the byte fast path everywhere below. */

static int utf8_cont(unsigned char c) { return (c & 0xC0) == 0x80; }

/* Decode the code point whose leader is at p. Invalid bytes decode as the
 * byte itself and advance one byte. */
static uint32_t utf8_decode(const char *p, size_t left, size_t *used) {
  unsigned char c = (unsigned char)p[0];
  if (c < 0x80) {
    *used = 1;
    return c;
  }
  if ((c & 0xE0) == 0xC0 && left >= 2 && utf8_cont((unsigned char)p[1])) {
    *used = 2;
    return ((uint32_t)(c & 0x1F) << 6) | (uint32_t)(p[1] & 0x3F);
  }
  if ((c & 0xF0) == 0xE0 && left >= 3 && utf8_cont((unsigned char)p[1]) &&
      utf8_cont((unsigned char)p[2])) {
    *used = 3;
    return ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) |
           (uint32_t)(p[2] & 0x3F);
  }
  if ((c & 0xF8) == 0xF0 && left >= 4 && utf8_cont((unsigned char)p[1]) &&
      utf8_cont((unsigned char)p[2]) && utf8_cont((unsigned char)p[3])) {
    *used = 4;
    return ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
           ((uint32_t)(p[2] & 0x3F) << 6) | (uint32_t)(p[3] & 0x3F);
  }
  *used = 1;
  return c;
}

/* Step one code point back from byte offset i. i is a code-point boundary.
 * Invalid bytes step one byte, the same rule as utf8_decode. */
static size_t utf8_step_back(const char *data, size_t i) {
  size_t back;
  size_t s;
  size_t used;
  if (i == 0)
    return 0;
  back = 1;
  while (back < 4 && back < i && utf8_cont((unsigned char)data[i - back]))
    back++;
  s = i - back;
  utf8_decode(data + s, back, &used);
  if (used == back)
    return s;
  return i - 1;
}

int64_t sz_string_ulen(const SzString *s) {
  if (!s)
    return 0;
  return s->ulen;
}

/* Byte offset of code-point index `cp`. Returns s->len when `cp` is the
 * code-point count (one past the end), or -1 when out of range.
 * A forward or backward walk reuses cp_hint. Sequential Str.charAt stays
 * linear. A token slice after that scan stays linear. */
static int64_t utf8_cp_off(const SzString *s, int64_t cp) {
  SzString *mut;
  size_t i;
  int64_t k;
  if (cp < 0)
    return -1;
  if (s->is_ascii)
    return cp <= (int64_t)s->len ? cp : -1;
  mut = (SzString *)s;
  if (s->cp_hint >= 0 && s->off_hint >= 0 && (size_t)s->off_hint <= s->len &&
      cp < s->cp_hint) {
    i = (size_t)s->off_hint;
    k = s->cp_hint;
    while (k > cp && i > 0) {
      i = utf8_step_back(s->data, i);
      k--;
    }
    if (k == cp) {
      mut->cp_hint = cp;
      mut->off_hint = (int64_t)i;
      return (int64_t)i;
    }
    i = 0;
    k = 0;
  } else if (s->cp_hint >= 0 && s->off_hint >= 0 &&
             (size_t)s->off_hint <= s->len && cp >= s->cp_hint) {
    i = (size_t)s->off_hint;
    k = s->cp_hint;
  } else {
    i = 0;
    k = 0;
  }
  while (i < s->len) {
    size_t used;
    if (k == cp) {
      mut->cp_hint = cp;
      mut->off_hint = (int64_t)i;
      return (int64_t)i;
    }
    utf8_decode(s->data + i, s->len - i, &used);
    i += used;
    k++;
  }
  if (k == cp) {
    mut->cp_hint = cp;
    mut->off_hint = (int64_t)s->len;
    return (int64_t)s->len;
  }
  return -1;
}

int64_t sz_string_uchar_at(const SzString *s, int64_t index) {
  int64_t off;
  size_t used;
  if (!s || index < 0)
    return -1;
  if (s->is_ascii)
    return (size_t)index < s->len ? (unsigned char)s->data[index] : -1;
  off = utf8_cp_off(s, index);
  if (off < 0 || (size_t)off >= s->len)
    return -1;
  return (int64_t)utf8_decode(s->data + off, s->len - (size_t)off, &used);
}

SzString *sz_string_uslice(const SzString *s, int64_t start, int64_t end) {
  int64_t ulen;
  int64_t a;
  int64_t b;
  if (!s || !s->data)
    return sz_string_from_cstr("");
  ulen = sz_string_ulen(s);
  if (start < 0)
    start = 0;
  if (end > ulen)
    end = ulen;
  if (start > end)
    start = end;
  if (start == end)
    return sz_string_from_cstr("");
  if (s->is_ascii)
    return sz_string_from_bytes(s->data + start, (size_t)(end - start));
  a = utf8_cp_off(s, start);
  b = utf8_cp_off(s, end);
  if (a < 0)
    a = (int64_t)s->len;
  if (b < 0)
    b = (int64_t)s->len;
  if (a > b)
    a = b;
  return sz_string_from_bytes(s->data + a, (size_t)(b - a));
}

SzString *sz_string_utake(const SzString *s, int64_t n) {
  if (n <= 0)
    return sz_string_from_cstr("");
  return sz_string_uslice(s, 0, n);
}

SzString *sz_string_udrop(const SzString *s, int64_t n) {
  int64_t len = sz_string_ulen(s);
  if (n <= 0)
    return sz_string_uslice(s, 0, len);
  return sz_string_uslice(s, n, len);
}

SzString *sz_string_utake_right(const SzString *s, int64_t n) {
  int64_t len = sz_string_ulen(s);
  if (n <= 0)
    return sz_string_from_cstr("");
  if (n >= len)
    return sz_string_uslice(s, 0, len);
  return sz_string_uslice(s, len - n, len);
}

SzString *sz_string_udrop_right(const SzString *s, int64_t n) {
  int64_t len = sz_string_ulen(s);
  if (n <= 0)
    return sz_string_uslice(s, 0, len);
  if (n >= len)
    return sz_string_from_cstr("");
  return sz_string_uslice(s, 0, len - n);
}

SzString *sz_string_ureverse(const SzString *s) {
  size_t n;
  size_t i = 0;
  size_t w;
  char *buf;
  SzString *out;
  if (!s || s->is_ascii)
    return sz_string_reverse(s);
  n = s->len;
  w = n;
  buf = (char *)sz_alloc(n + 1);
  while (i < n) {
    size_t used;
    (void)utf8_decode(s->data + i, n - i, &used);
    w -= used;
    memcpy(buf + w, s->data + i, used);
    i += used;
  }
  buf[n] = '\0';
  out = sz_string_from_bytes(buf, n);
  sz_free(buf);
  return out;
}

/* Code-point count of the byte range [0, byte_end). */
static int64_t utf8_cp_before(const SzString *s, int64_t byte_end) {
  size_t i = 0;
  int64_t k = 0;
  size_t end;
  if (byte_end <= 0)
    return 0;
  end = (size_t)byte_end;
  if (end > s->len)
    end = s->len;
  while (i < end) {
    size_t used;
    utf8_decode(s->data + i, s->len - i, &used);
    k++;
    i += used;
  }
  return k;
}

int64_t sz_string_uindex_of(const SzString *s, const SzString *needle) {
  int64_t at = sz_string_index_of(s, needle);
  if (at < 0 || !s || s->is_ascii)
    return at;
  return utf8_cp_before(s, at);
}

int64_t sz_string_ulast_index_of(const SzString *s, const SzString *needle) {
  if (needle && needle->len == 0)
    return sz_string_ulen(s);
  {
    int64_t at = sz_string_last_index_of(s, needle);
    if (at < 0 || !s || s->is_ascii)
      return at;
    return utf8_cp_before(s, at);
  }
}

int64_t sz_string_starts_with(const SzString *s, const SzString *prefix) {
  return sz_string_index_of(s, prefix) == 0 ? 1 : 0;
}

int64_t sz_string_contains(const SzString *s, const SzString *needle) {
  return sz_string_index_of(s, needle) >= 0 ? 1 : 0;
}

enum { SZ_RE_MAX_PAT = 1024, SZ_RE_MAX_MATCH = 32 };

static int sz_re_nul_ok(const SzString *s) {
  return s && s->data && strlen(s->data) == s->len;
}

/* 0 compiled, 1 empty pattern, -1 fail. Caller calls regfree when 0. */
static int sz_re_compile(const SzString *pat, regex_t *re) {
  if (!pat || !pat->data)
    return -1;
  if (pat->len > SZ_RE_MAX_PAT)
    return -1;
  if (strlen(pat->data) != pat->len)
    return -1;
  if (pat->len == 0)
    return 1;
  if (regcomp(re, pat->data, REG_EXTENDED) != 0)
    return -1;
  return 0;
}

static SzString *sz_re_group(const char *text, const regmatch_t *m) {
  if (!m || m->rm_so < 0)
    return sz_string_from_bytes("", 0);
  return sz_string_from_bytes(text + m->rm_so, (size_t)(m->rm_eo - m->rm_so));
}

/* POSIX ERE. Full-string match on UTF-8 bytes. No capture.
 * A bad pattern, a NUL in the text, or a pattern over 1024 bytes is 0.
 * Empty pattern: match only the empty string. Do not call libc regex for
 * that case. Darwin and glibc disagree on empty vs empty. */
int64_t sz_string_matches(const SzString *s, const SzString *pat) {
  regex_t re;
  regmatch_t m;
  int crc;
  int rc;

  crc = sz_re_compile(pat, &re);
  if (crc == 1)
    return s && s->len == 0 ? 1 : 0;
  if (crc != 0)
    return 0;
  if (!sz_re_nul_ok(s)) {
    regfree(&re);
    return 0;
  }
  rc = regexec(&re, s->data, 1, &m, 0);
  regfree(&re);
  if (rc != 0)
    return 0;
  if (m.rm_so != 0 || (size_t)m.rm_eo != s->len)
    return 0;
  return 1;
}

/* First match. Cell 0 is the full match. Later cells are groups.
 * Empty list when there is no match or the pattern is bad. Empty pattern
 * does not match. */
SzList *sz_string_capture(const SzString *s, const SzString *pat) {
  regex_t re;
  regmatch_t m[SZ_RE_MAX_MATCH];
  size_t nmatch;
  size_t i;
  int crc;
  SzList *acc = NULL;

  crc = sz_re_compile(pat, &re);
  if (crc != 0)
    return NULL;
  if (!sz_re_nul_ok(s)) {
    regfree(&re);
    return NULL;
  }
  nmatch = re.re_nsub + 1;
  if (nmatch > SZ_RE_MAX_MATCH)
    nmatch = SZ_RE_MAX_MATCH;
  if (regexec(&re, s->data, nmatch, m, 0) != 0) {
    regfree(&re);
    return NULL;
  }
  i = nmatch;
  while (i > 0) {
    SzString *g;
    SzList *old;
    i--;
    g = sz_re_group(s->data, &m[i]);
    old = acc;
    acc = sz_list_cons(g, old);
    sz_release(g);
    sz_release(old);
  }
  regfree(&re);
  return acc;
}

/* Replace the first match with a literal string. No backreferences.
 * A miss, a bad pattern, an empty pattern, or a NUL in the text copies s. */
SzString *sz_string_replace_match(const SzString *s, const SzString *pat,
                                  const SzString *repl) {
  regex_t re;
  regmatch_t m;
  int crc;
  size_t slen;
  const char *text;
  const char *rp;
  size_t nrepl;
  size_t out_len;
  char *buf;
  SzString *out;

  slen = s && s->data ? s->len : 0;
  text = s && s->data ? s->data : "";
  nrepl = repl && repl->data ? repl->len : 0;
  rp = repl && repl->data ? repl->data : "";
  crc = sz_re_compile(pat, &re);
  if (crc != 0)
    return sz_string_from_bytes(text, slen);
  if (!sz_re_nul_ok(s)) {
    regfree(&re);
    return sz_string_from_bytes(text, slen);
  }
  if (regexec(&re, text, 1, &m, 0) != 0 || m.rm_so < 0) {
    regfree(&re);
    return sz_string_from_bytes(text, slen);
  }
  out_len = slen - (size_t)(m.rm_eo - m.rm_so) + nrepl;
  buf = (char *)sz_alloc(out_len + 1);
  memcpy(buf, text, (size_t)m.rm_so);
  if (nrepl)
    memcpy(buf + (size_t)m.rm_so, rp, nrepl);
  memcpy(buf + (size_t)m.rm_so + nrepl, text + (size_t)m.rm_eo,
         slen - (size_t)m.rm_eo);
  buf[out_len] = '\0';
  out = sz_string_from_bytes(buf, out_len);
  sz_free(buf);
  regfree(&re);
  return out;
}

int64_t sz_string_ends_with(const SzString *s, const SzString *suffix) {
  size_t slen;
  size_t n;
  if (!suffix)
    return 0;
  n = suffix->len;
  if (n == 0)
    return 1;
  if (!s || n > s->len)
    return 0;
  slen = s->len;
  return memcmp(s->data + slen - n, suffix->data, n) == 0 ? 1 : 0;
}

int64_t sz_string_to_int(const SzString *s, int64_t dflt) {
  const char *p;
  char *end;
  long long v;
  if (!s || !s->data || s->len == 0)
    return dflt;
  errno = 0;
  p = s->data;
  v = strtoll(p, &end, 10);
  if (end == p || *end != '\0' || errno == ERANGE)
    return dflt;
  return (int64_t)v;
}

static SzAdt *parse_int_error(const char *message) {
  SzString *error = sz_string_from_cstr(message);
  SzAdt *result = sz_adt_new(0, error);
  sz_release(error);
  return result;
}

SzAdt *sz_string_parse_int(const SzString *s) {
  size_t i = 0;
  int negative = 0;
  int overflow = 0;
  uint64_t value = 0;
  uint64_t limit;
  void *payload;
  SzAdt *result;
  if (!s || !s->len)
    return parse_int_error("Str.parseInt: invalid integer");
  if (s->data[0] == '-' || s->data[0] == '+') {
    negative = s->data[0] == '-';
    i++;
  }
  if (i == s->len)
    return parse_int_error("Str.parseInt: invalid integer");
  limit = negative ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX;
  for (; i < s->len; i++) {
    unsigned char c = (unsigned char)s->data[i];
    unsigned digit;
    if (c < '0' || c > '9')
      return parse_int_error("Str.parseInt: invalid integer");
    digit = c - '0';
    if (value > (limit - digit) / 10)
      overflow = 1;
    if (!overflow)
      value = value * 10 + digit;
  }
  if (overflow)
    return parse_int_error("Str.parseInt: out of range");
  payload = sz_box_i64(negative ? (value == limit ? INT64_MIN : -(int64_t)value)
                              : (int64_t)value);
  result = sz_adt_new(1, payload);
  sz_release(payload);
  return result;
}

SzString *sz_string_replace(const SzString *s, const SzString *oldv, const SzString *newv) {
  const char *src;
  const char *oldp;
  const char *newp;
  size_t slen;
  size_t nold;
  size_t nnew;
  size_t count;
  size_t out_len;
  size_t i;
  size_t o;
  char *buf;
  SzString *out;
  slen = s && s->data ? s->len : 0;
  src = s && s->data ? s->data : "";
  nold = oldv && oldv->data ? oldv->len : 0;
  nnew = newv && newv->data ? newv->len : 0;
  oldp = oldv && oldv->data ? oldv->data : "";
  newp = newv && newv->data ? newv->data : "";
  if (nold == 0)
    return sz_string_from_bytes(src, slen);
  count = 0;
  i = 0;
  while (i + nold <= slen) {
    if (memcmp(src + i, oldp, nold) == 0) {
      count++;
      i += nold;
    } else {
      i++;
    }
  }
  if (nnew > nold) {
    size_t grow = nnew - nold;
    if (count != 0 && grow > ((size_t)-1) / count)
      sz_panic("sz_string_replace: result too large");
    if (count * grow > ((size_t)-1) - slen)
      sz_panic("sz_string_replace: result too large");
    out_len = slen + count * grow;
  } else {
    out_len = slen - count * (nold - nnew);
  }
  buf = (char *)sz_alloc(out_len + 1);
  i = 0;
  o = 0;
  while (i < slen) {
    if (i + nold <= slen && memcmp(src + i, oldp, nold) == 0) {
      if (nnew) {
        memcpy(buf + o, newp, nnew);
        o += nnew;
      }
      i += nold;
    } else {
      buf[o++] = src[i++];
    }
  }
  buf[out_len] = '\0';
  out = sz_string_from_bytes(buf, out_len);
  sz_free(buf);
  return out;
}

SzList *sz_string_split(const SzString *s, const SzString *sep) {
  size_t slen = s && s->data ? s->len : 0;
  const char *src = s && s->data ? s->data : "";
  size_t nsep = sep && sep->data ? sep->len : 0;
  const char *sepp = sep && sep->data ? sep->data : "";
  SzList *acc = NULL;
  size_t i;
  size_t start;
  SzString *part;
  SzList *old;
  SzList *rev;
  if (nsep == 0) {
    SzString *one = sz_string_from_bytes(src, slen);
    acc = sz_list_cons(one, NULL);
    sz_release(one);
    return acc;
  }
  i = 0;
  start = 0;
  while (i + nsep <= slen) {
    if (memcmp(src + i, sepp, nsep) == 0) {
      part = sz_string_from_bytes(src + start, i - start);
      old = acc;
      acc = sz_list_cons(part, old);
      sz_release(part);
      sz_release(old);
      i += nsep;
      start = i;
    } else {
      i++;
    }
  }
  part = sz_string_from_bytes(src + start, slen - start);
  old = acc;
  acc = sz_list_cons(part, old);
  sz_release(part);
  sz_release(old);
  rev = sz_list_reverse(acc);
  sz_release(acc);
  return rev;
}

static int str_is_ws(unsigned char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

SzString *sz_string_trim(const SzString *s) {
  size_t i;
  size_t j;
  if (!s || !s->data || s->len == 0)
    return sz_string_from_cstr("");
  i = 0;
  j = s->len;
  while (i < j && str_is_ws((unsigned char)s->data[i]))
    i++;
  while (j > i && str_is_ws((unsigned char)s->data[j - 1]))
    j--;
  return sz_string_from_bytes(s->data + i, j - i);
}

int64_t sz_string_is_empty(const SzString *s) {
  return (!s || !s->data || s->len == 0) ? 1 : 0;
}

int64_t sz_string_non_empty(const SzString *s) {
  return sz_string_is_empty(s) ? 0 : 1;
}

static SzString *sz_string_ascii_case(const SzString *s, int to_upper) {
  size_t n = s && s->data ? s->len : 0;
  const char *src = s && s->data ? s->data : "";
  char *buf = (char *)sz_alloc(n + 1);
  size_t i;
  SzString *out;
  for (i = 0; i < n; i++) {
    unsigned char c = (unsigned char)src[i];
    if (to_upper) {
      if (c >= 'a' && c <= 'z')
        c = (unsigned char)(c - 32);
    } else if (c >= 'A' && c <= 'Z') {
      c = (unsigned char)(c + 32);
    }
    buf[i] = (char)c;
  }
  buf[n] = '\0';
  out = sz_string_from_bytes(buf, n);
  sz_free(buf);
  return out;
}

SzString *sz_string_to_lower(const SzString *s) { return sz_string_ascii_case(s, 0); }

SzString *sz_string_to_upper(const SzString *s) { return sz_string_ascii_case(s, 1); }

SzString *sz_string_capitalize(const SzString *s) {
  size_t n = s && s->data ? s->len : 0;
  const char *src = s && s->data ? s->data : "";
  char *buf = (char *)sz_alloc(n + 1);
  size_t i;
  SzString *out;
  for (i = 0; i < n; i++) {
    unsigned char c = (unsigned char)src[i];
    if (i == 0 && c >= 'a' && c <= 'z')
      c = (unsigned char)(c - 32);
    buf[i] = (char)c;
  }
  buf[n] = '\0';
  out = sz_string_from_bytes(buf, n);
  sz_free(buf);
  return out;
}

SzString *sz_string_repeat(const SzString *s, int64_t n) {
  size_t slen = s && s->data ? s->len : 0;
  const char *src = s && s->data ? s->data : "";
  size_t times;
  size_t out_len;
  char *buf;
  SzString *out;
  size_t i;
  if (n <= 0)
    return sz_string_from_cstr("");
  if (slen == 0)
    return sz_string_from_cstr("");
  if ((uint64_t)n > (uint64_t)SIZE_MAX)
    sz_panic("Str.repeat too large");
  times = (size_t)n;
  if (slen > SIZE_MAX / times)
    sz_panic("Str.repeat too large");
  out_len = slen * times;
  buf = (char *)sz_alloc(out_len + 1);
  for (i = 0; i < times; i++)
    memcpy(buf + i * slen, src, slen);
  buf[out_len] = '\0';
  out = sz_string_from_bytes(buf, out_len);
  sz_free(buf);
  return out;
}

static SzString *sz_string_copy(const SzString *s) {
  size_t n = s && s->data ? s->len : 0;
  const char *src = s && s->data ? s->data : "";
  return sz_string_from_bytes(src, n);
}

SzString *sz_string_strip_prefix(const SzString *s, const SzString *prefix) {
  size_t slen = s && s->data ? s->len : 0;
  size_t plen = prefix && prefix->data ? prefix->len : 0;
  if (!sz_string_starts_with(s, prefix))
    return sz_string_copy(s);
  return sz_string_from_bytes((s && s->data) ? s->data + plen : "", slen - plen);
}

SzString *sz_string_strip_suffix(const SzString *s, const SzString *suffix) {
  size_t slen = s && s->data ? s->len : 0;
  size_t n = suffix && suffix->data ? suffix->len : 0;
  if (!sz_string_ends_with(s, suffix))
    return sz_string_copy(s);
  return sz_string_from_bytes((s && s->data) ? s->data : "", slen - n);
}

static SzString *sz_string_pad(const SzString *s, int64_t n, const SzString *pad, int left) {
  int64_t slen = sz_string_ulen(s);
  int64_t plen = sz_string_ulen(pad);
  size_t sbytes = s && s->data ? s->len : 0;
  size_t pbytes = pad && pad->data ? pad->len : 0;
  const char *src = s && s->data ? s->data : "";
  const char *psrc = pad && pad->data ? pad->data : "";
  int64_t need;
  size_t fill_bytes;
  size_t po;
  size_t off;
  int64_t k;
  char *buf;
  SzString *out;
  size_t want;
  if (n <= 0 || n <= slen)
    return sz_string_copy(s);
  if (plen <= 0)
    return sz_string_copy(s);
  need = n - slen;
  if ((uint64_t)need > (uint64_t)SIZE_MAX / 4)
    sz_panic("Str.pad too large");
  fill_bytes = 0;
  po = 0;
  for (k = 0; k < need; k++) {
    size_t used;
    if (po >= pbytes)
      po = 0;
    utf8_decode(psrc + po, pbytes - po, &used);
    if (used > SIZE_MAX - fill_bytes)
      sz_panic("Str.pad too large");
    fill_bytes += used;
    po += used;
  }
  if (fill_bytes > SIZE_MAX - sbytes)
    sz_panic("Str.pad too large");
  want = fill_bytes + sbytes;
  buf = (char *)sz_alloc(want + 1);
  po = 0;
  if (left) {
    off = 0;
    for (k = 0; k < need; k++) {
      size_t used;
      if (po >= pbytes)
        po = 0;
      utf8_decode(psrc + po, pbytes - po, &used);
      memcpy(buf + off, psrc + po, used);
      off += used;
      po += used;
    }
    memcpy(buf + fill_bytes, src, sbytes);
  } else {
    memcpy(buf, src, sbytes);
    off = sbytes;
    for (k = 0; k < need; k++) {
      size_t used;
      if (po >= pbytes)
        po = 0;
      utf8_decode(psrc + po, pbytes - po, &used);
      memcpy(buf + off, psrc + po, used);
      off += used;
      po += used;
    }
  }
  buf[want] = '\0';
  out = sz_string_from_bytes(buf, want);
  sz_free(buf);
  return out;
}

SzString *sz_string_pad_left(const SzString *s, int64_t n, const SzString *pad) {
  return sz_string_pad(s, n, pad, 1);
}

SzString *sz_string_pad_right(const SzString *s, int64_t n, const SzString *pad) {
  return sz_string_pad(s, n, pad, 0);
}

int64_t sz_string_is_blank(const SzString *s) {
  size_t i;
  if (!s || !s->data || s->len == 0)
    return 1;
  for (i = 0; i < s->len; i++) {
    if (!str_is_ws((unsigned char)s->data[i]))
      return 0;
  }
  return 1;
}

/* One line per break. Interior empty lines stay. A break at the end does
 * not add a line. Empty text gives an empty list. */
SzList *sz_string_lines(const SzString *s) {
  SzList *acc = NULL;
  size_t i = 0;
  size_t len = s && s->data ? s->len : 0;
  const char *data = s && s->data ? s->data : "";
  while (i < len) {
    size_t start = i;
    size_t end;
    SzString *line;
    SzList *old;
    while (i < len && data[i] != '\n' && data[i] != '\r')
      i++;
    end = i;
    if (i < len && data[i] == '\r')
      i++;
    if (i < len && data[i] == '\n')
      i++;
    line = sz_string_from_bytes(data + start, end - start);
    old = acc;
    acc = sz_list_cons(line, old);
    sz_release(line);
    sz_release(old);
  }
  {
    SzList *rev = sz_list_reverse(acc);
    sz_release(acc);
    return rev;
  }
}

void *sz_box_i64(int64_t n) {
  int64_t *p = (int64_t *)sz_rc_alloc(sizeof(int64_t), SZ_RC_BOX);
  *p = n;
  return p;
}

void *sz_box_float_bits(int64_t bits) {
  int64_t *p = (int64_t *)sz_rc_alloc(sizeof(int64_t), SZ_RC_FLOAT_BOX);
  *p = bits;
  return p;
}

int64_t sz_unbox_i64(const void *p) {
  return p ? *(const int64_t *)p : 0;
}

int32_t sz_map_infer_key_kind(const void *key) {
  if (!sz_is_rc(key))
    return 1;
  return sz_rc_hdr(key)->kind == SZ_RC_BOX ? 0 : 1;
}

static int list_eq(const SzList *a, const SzList *b) {
  while (a && b) {
    if (!sz_ptr_eq(a->head, b->head))
      return 0;
    a = a->tail;
    b = b->tail;
  }
  return a == NULL && b == NULL;
}

static int map_subset_eq(const SzMap *a, SzMap *b) {
  if (!a)
    return 1;
  if (sz_map_contains(b, a->key) == 0)
    return 0;
  if (!sz_ptr_eq(a->val, sz_map_get_or(b, a->key, NULL)))
    return 0;
  return map_subset_eq(a->left, b) && map_subset_eq(a->right, b);
}

static int map_eq(const SzMap *a, const SzMap *b) {
  if (!a || !b)
    return 0;
  if (a->key_kind != b->key_kind)
    return 0;
  if (sz_map_size((SzMap *)a) != sz_map_size((SzMap *)b))
    return 0;
  return map_subset_eq(a, (SzMap *)b);
}

static int adt_eq(const SzAdt *a, const SzAdt *b) {
  if (a->tag != b->tag)
    return 0;
  return sz_ptr_eq(a->payload, b->payload);
}

static int pair_eq(const SzPair *a, const SzPair *b) {
  return sz_ptr_eq(a->left, b->left) && sz_ptr_eq(a->right, b->right);
}

static int either_eq(const SzEither *a, const SzEither *b) {
  if (a->is_right != b->is_right)
    return 0;
  if (a->is_right)
    return sz_ptr_eq(a->as.right, b->as.right);
  return sz_ptr_eq(a->as.left, b->as.left);
}

static int error_eq(const SzError *a, const SzError *b) {
  if (a->code != b->code)
    return 0;
  return sz_ptr_eq(a->message, b->message) && sz_ptr_eq(a->payload, b->payload);
}

int sz_ptr_eq(const void *a, const void *b) {
  uint32_t ka;
  double x, y;
  int64_t xb, yb;
  if (!a || !b)
    return a == b;
  if (!sz_is_rc(a) || !sz_is_rc(b))
    return a == b;
  ka = sz_rc_hdr(a)->kind;
  if (ka != sz_rc_hdr(b)->kind)
    return 0;
  switch (ka) {
  case SZ_RC_STRING:
    return sz_string_eq((const SzString *)a, (const SzString *)b);
  case SZ_RC_BOX:
    return sz_unbox_i64(a) == sz_unbox_i64(b);
  case SZ_RC_FLOAT_BOX:
    xb = sz_unbox_i64(a);
    yb = sz_unbox_i64(b);
    memcpy(&x, &xb, sizeof(x));
    memcpy(&y, &yb, sizeof(y));
    return x == y;
  case SZ_RC_LIST:
    return list_eq((const SzList *)a, (const SzList *)b);
  case SZ_RC_MAP:
    return map_eq((const SzMap *)a, (const SzMap *)b);
  case SZ_RC_ADT:
    return adt_eq((const SzAdt *)a, (const SzAdt *)b);
  case SZ_RC_PAIR:
    return pair_eq((const SzPair *)a, (const SzPair *)b);
  case SZ_RC_EITHER:
    return either_eq((const SzEither *)a, (const SzEither *)b);
  case SZ_RC_ERROR:
    return error_eq((const SzError *)a, (const SzError *)b);
  default:
    return a == b;
  }
}

/* --- errors / Either / ADT / Pair ---------------------------------------- */

SzError *sz_error_new(int32_t code, const char *msg) {
  SzError *e = (SzError *)sz_rc_alloc(sizeof(SzError), SZ_RC_ERROR);
  e->code = code;
  e->message = sz_string_from_cstr(msg ? msg : "error");
  e->payload = e->message;
  sz_retain(e->payload);
  return e;
}

SzError *sz_error_value(void *payload) {
  SzError *e = sz_error_new(1, "typed failure");
  sz_release(e->payload);
  e->payload = payload;
  sz_retain(payload);
  if (sz_rc_kind(payload) == SZ_RC_STRING) {
    sz_release(e->message);
    e->message = payload;
    sz_retain(e->message);
    if (e->message->rejection)
      e->code = SZ_ERROR_PROPERTY_REJECT;
  }
  return e;
}

void sz_error_free(SzError *err) { sz_release(err); }

SzString *sz_error_message(const SzError *err) {
  if (!err || !err->message)
    return sz_string_from_cstr("error");
  sz_retain(err->message);
  return err->message;
}

SzEither *sz_either_right(void *value) {
  SzEither *e = (SzEither *)sz_rc_alloc(sizeof(SzEither), SZ_RC_EITHER);
  e->is_right = 1;
  sz_retain(value);
  e->as.right = value;
  return e;
}

SzEither *sz_either_left(SzError *err) {
  SzEither *e = (SzEither *)sz_rc_alloc(sizeof(SzEither), SZ_RC_EITHER);
  e->is_right = 0;
  sz_retain(err);
  e->as.left = err;
  return e;
}

void sz_either_free(SzEither *e) { sz_release(e); }

static SzAdt *sz_either_to_result(SzEither *e) {
  SzAdt *adt;
  if (e && e->is_right) {
    void *payload = e->as.right;
    e->as.right = NULL;
    adt = sz_adt_new(1, payload);
    sz_release(payload);
  } else {
    adt = sz_adt_new(0, e && e->as.left ? e->as.left->payload : NULL);
  }
  sz_either_free(e);
  return adt;
}

static SzIo *attempt_as_result_cont(void *value, void *env) {
  (void)env;
  return pure_drop(sz_either_to_result((SzEither *)value));
}

SzIo *sz_io_attempt_as_result(SzIo *inner) {
  if (!inner)
    sz_panic("sz_io_attempt_as_result(null)");
  return fm_drop(sz_io_attempt(inner), attempt_as_result_cont, NULL);
}

SzAdt *sz_adt_new(int32_t tag, void *payload) {
  SzAdt *a = (SzAdt *)sz_rc_alloc(sizeof(SzAdt), SZ_RC_ADT);
  a->tag = tag;
  a->payload = payload;
  sz_retain(payload);
  return a;
}

int32_t sz_adt_tag(const SzAdt *adt) { return adt ? adt->tag : -1; }

void *sz_adt_payload(const SzAdt *adt) { return adt ? adt->payload : NULL; }

SzPair *sz_pair_new(void *left, void *right) {
  SzPair *p = (SzPair *)sz_rc_alloc(sizeof(SzPair), SZ_RC_PAIR);
  sz_retain(left);
  sz_retain(right);
  p->left = left;
  p->right = right;
  return p;
}

void *sz_pair_left(const SzPair *p) {
  if (!p)
    sz_panic("tuple._1 on null");
  return p->left;
}

void *sz_pair_right(const SzPair *p) {
  if (!p)
    sz_panic("tuple._2 on null");
  return p->right;
}

void sz_pair_free(SzPair *p) { sz_release(p); }

/* --- IO constructors ----------------------------------------------------- */

static SzIo *sz_io_new(SzIoTag tag) {
  SzIo *io = (SzIo *)sz_rc_alloc(sizeof(SzIo), SZ_RC_IO);
  memset(io, 0, sizeof(SzIo));
  io->tag = tag;
  return io;
}

SzIo *sz_io_pure(void *value) {
  SzIo *io = sz_io_new(SZ_IO_PURE);
  sz_retain(value);
  io->as.pure_value = value;
  return io;
}

SzIo *sz_io_delay(SzThunk thunk, void *env) {
  if (!thunk)
    sz_panic("sz_io_delay(null thunk)");
  SzIo *io = sz_io_new(SZ_IO_DELAY);
  io->as.delay.thunk = thunk;
  sz_retain(env);
  io->as.delay.env = env;
  return io;
}

SzIo *sz_io_flatmap(SzIo *inner, SzCont cont, void *env) {
  if (!inner || !cont)
    sz_panic("sz_io_flatmap(null)");
  SzIo *io = sz_io_new(SZ_IO_FLATMAP);
  sz_retain(inner);
  io->as.flatmap.inner = inner;
  io->as.flatmap.cont = cont;
  sz_retain(env);
  io->as.flatmap.env = env;
  return io;
}

SzIo *sz_io_fail(SzError *err) {
  SzIo *io = sz_io_new(SZ_IO_FAIL);
  sz_retain(err);
  io->as.fail = err;
  return io;
}

SzIo *sz_io_fail_cstr(const char *msg) {
  return fail_drop(sz_error_new(1, msg ? msg : "fail"));
}

SzIo *sz_io_println(SzString *msg) {
  if (!msg)
    sz_panic("sz_io_println(null)");
  SzIo *io = sz_io_new(SZ_IO_PRINTLN);
  io->as.println = msg;
  sz_retain(msg);
  return io;
}

SzIo *sz_io_println_cstr(const char *msg) {
  SzString *s = sz_string_from_cstr(msg);
  SzIo *io = sz_io_println(s);
  sz_release(s);
  return io;
}

SzIo *sz_io_handle_error_with(SzIo *inner, SzErrorHandler handler, void *env) {
  if (!inner || !handler)
    sz_panic("sz_io_handle_error_with(null)");
  SzIo *io = sz_io_new(SZ_IO_HANDLE_ERROR);
  sz_retain(inner);
  io->as.handle_error.inner = inner;
  io->as.handle_error.handler = handler;
  sz_retain(env);
  io->as.handle_error.env = env;
  return io;
}

SzIo *sz_io_attempt(SzIo *inner) {
  if (!inner)
    sz_panic("sz_io_attempt(null)");
  SzIo *io = sz_io_new(SZ_IO_ATTEMPT);
  sz_retain(inner);
  io->as.attempt_inner = inner;
  return io;
}

static SzIo *handle_value(SzError *err, void *env) {
  SzPair *pack = env;
  SzCont handler = (SzCont)pack->left;
  void *value = err ? err->payload : NULL;
  sz_retain(value);
  sz_error_free(err);
  return handler(value, pack->right);
}

SzIo *sz_io_handle_value(SzIo *inner, SzCont handler, void *env) {
  SzPair *pack = sz_pair_new((void *)handler, env);
  SzIo *io = sz_io_handle_error_with(inner, handle_value, pack);
  sz_release(pack);
  return io;
}

SzIo *sz_io_sleep_ms(int64_t ms) {
  SzIo *io = sz_io_new(SZ_IO_SLEEP_MS);
  io->as.sleep_ms = ms < 0 ? 0 : ms;
  return io;
}

SzIo *sz_io_race(SzIo *left, SzIo *right) {
  if (!left || !right)
    sz_panic("sz_io_race(null)");
  SzIo *io = sz_io_new(SZ_IO_RACE);
  sz_retain(left);
  sz_retain(right);
  io->as.race.left = left;
  io->as.race.right = right;
  return io;
}

SzIo *sz_io_both(SzIo *left, SzIo *right) {
  if (!left || !right)
    sz_panic("sz_io_both(null)");
  SzIo *io = sz_io_new(SZ_IO_BOTH);
  sz_retain(left);
  sz_retain(right);
  io->as.both.left = left;
  io->as.both.right = right;
  return io;
}

SzIo *sz_io_ensure(SzIo *inner, SzIo *finalizer) {
  if (!inner || !finalizer)
    sz_panic("sz_io_ensure(null)");
  SzIo *io = sz_io_new(SZ_IO_ENSURE);
  sz_retain(inner);
  sz_retain(finalizer);
  io->as.ensure.inner = inner;
  io->as.ensure.finalizer = finalizer;
  return io;
}

SzIo *sz_io_timeout(int64_t ms, SzIo *inner) {
  if (!inner)
    sz_panic("sz_io_timeout(null)");
  SzIo *io = sz_io_new(SZ_IO_TIMEOUT);
  io->as.timeout.ms = ms < 0 ? 0 : ms;
  sz_retain(inner);
  io->as.timeout.inner = inner;
  return io;
}

SzIo *sz_io_forever(SzIo *inner) {
  if (!inner)
    sz_panic("sz_io_forever(null)");
  SzIo *io = sz_io_new(SZ_IO_FOREVER);
  sz_retain(inner);
  io->as.loop.inner = inner;
  io->as.loop.n = 0;
  return io;
}

SzIo *sz_io_repeat_n(int64_t n, SzIo *inner) {
  if (!inner)
    sz_panic("sz_io_repeat_n(null)");
  SzIo *io = sz_io_new(SZ_IO_REPEAT_N);
  sz_retain(inner);
  io->as.loop.inner = inner;
  io->as.loop.n = n < 0 ? 0 : n;
  return io;
}

SzIo *sz_io_retry_n(int64_t n, SzIo *inner) {
  if (!inner)
    sz_panic("sz_io_retry_n(null)");
  SzIo *io = sz_io_new(SZ_IO_RETRY_N);
  sz_retain(inner);
  io->as.loop.inner = inner;
  io->as.loop.n = n < 0 ? 0 : n;
  return io;
}

/* pack = pair(rest, pair(acc, pair(fn_env, fn))). fn is not RC. */
static SzIo *foreach_go(SzPair *pack, int discard);

static SzIo *foreach_continue(void *value, void *env, int discard) {
  SzPair *pack = (SzPair *)env;
  SzPair *mid = (SzPair *)pack->right;
  SzPair *fnpack = (SzPair *)mid->right;
  SzList *rest = sz_list_tail(pack->left);
  SzList *acc;
  SzPair *new_mid;
  SzPair *next;
  SzIo *io;
  if (discard) {
    sz_release(value);
    acc = (SzList *)mid->left;
    sz_retain(acc);
  } else {
    acc = sz_list_cons(value, (SzList *)mid->left);
    sz_release(value);
  }
  sz_retain(rest);
  sz_retain(fnpack);
  new_mid = sz_pair_new(acc, fnpack);
  next = sz_pair_new(rest, new_mid);
  sz_release(acc);
  sz_release(fnpack);
  sz_release(new_mid);
  sz_release(rest);
  io = foreach_go(next, discard);
  sz_release(next);
  return io;
}

static SzIo *foreach_after(void *value, void *env) {
  return foreach_continue(value, env, 0);
}

static SzIo *foreach_discard_after(void *value, void *env) {
  return foreach_continue(value, env, 1);
}

static SzIo *foreach_go(SzPair *pack, int discard) {
  SzPair *mid;
  SzPair *fnpack;
  SzCont fn;
  void *head;
  SzIo *item;
  SzIo *io;
  if (!pack)
    return sz_io_fail_cstr("IO.foreach: null pack");
  if (sz_list_is_empty((SzList *)pack->left)) {
    if (discard)
      return sz_io_pure(NULL);
    {
      SzList *out = sz_list_reverse((SzList *)((SzPair *)pack->right)->left);
      io = sz_io_pure(out);
      sz_release(out);
      return io;
    }
  }
  mid = (SzPair *)pack->right;
  fnpack = (SzPair *)mid->right;
  fn = (SzCont)fnpack->right;
  if (!fn)
    return sz_io_fail_cstr("IO.foreach: null callback");
  head = sz_list_head((SzList *)pack->left);
  item = fn(head, fnpack->left);
  if (!item)
    return sz_io_fail_cstr("IO.foreach: callback returned null");
  io = sz_io_flatmap(item, discard ? foreach_discard_after : foreach_after,
                     pack);
  sz_release(item);
  return io;
}

static SzIo *foreach_start(SzList *xs, SzCont f, void *env, int discard) {
  SzPair *fnpack;
  SzPair *mid;
  SzPair *pack;
  SzIo *io;
  if (!f)
    sz_panic("sz_io_foreach(null fn)");
  fnpack = sz_pair_new(env, (void *)f);
  mid = sz_pair_new(NULL, fnpack);
  pack = sz_pair_new(xs, mid);
  sz_release(fnpack);
  sz_release(mid);
  io = foreach_go(pack, discard);
  sz_release(pack);
  return io;
}

SzIo *sz_io_foreach(SzList *xs, SzCont f, void *env) {
  return foreach_start(xs, f, env, 0);
}

SzIo *sz_io_foreach_discard(SzList *xs, SzCont f, void *env) {
  return foreach_start(xs, f, env, 1);
}

SzIo *sz_io_when(int64_t cond, SzIo *inner) {
  if (!inner)
    sz_panic("sz_io_when(null)");
  if (cond) {
    sz_retain(inner);
    return inner;
  }
  return sz_io_pure(NULL);
}

SzIo *sz_io_unless(int64_t cond, SzIo *inner) {
  return sz_io_when(cond ? 0 : 1, inner);
}

SzIo *sz_fiber_fork(SzIo *inner) {
  if (!inner)
    sz_panic("sz_fiber_fork(null)");
  SzIo *io = sz_io_new(SZ_IO_FORK);
  sz_retain(inner);
  io->as.fork_inner = inner;
  return io;
}

SzIo *sz_fiber_join(void *fiber) {
  if (!fiber)
    return sz_io_fail_cstr("Fiber.join: null fiber");
  SzIo *io = sz_io_new(SZ_IO_JOIN);
  io->as.fiber = fiber;
  return io;
}

SzIo *sz_fiber_interrupt(void *fiber) {
  if (!fiber)
    return sz_io_fail_cstr("Fiber.interrupt: null fiber");
  SzIo *io = sz_io_new(SZ_IO_INTERRUPT);
  io->as.fiber = fiber;
  return io;
}

SzIo *sz_io_queue_take(SzQueue *q) {
  SzIo *io = sz_io_new(SZ_IO_QUEUE_TAKE);
  sz_retain(q);
  io->as.queue_take = q;
  return io;
}

SzIo *sz_io_deferred_get(SzDeferred *d) {
  SzIo *io = sz_io_new(SZ_IO_DEFERRED_GET);
  sz_retain(d);
  io->as.deferred_get = d;
  return io;
}

static SzIo *sz_io_poll_fd(int fd, int events) {
  SzIo *io;
  if (fd < 0)
    return sz_io_fail_cstr("poll: invalid fd");
  io = sz_io_new(SZ_IO_POLL_FD);
  io->as.poll.fd = fd;
  io->as.poll.events = events ? events : POLLIN;
  return io;
}

SzIo *sz_io_poll_readable(int fd) { return sz_io_poll_fd(fd, POLLIN); }

SzIo *sz_io_poll_writable(int fd) { return sz_io_poll_fd(fd, POLLOUT); }

/* --- cooperative fiber scheduler (single-threaded, deterministic) -------- */

typedef enum ContKind {
  CONT_FLATMAP = 1,
  CONT_HANDLE = 2,
  CONT_ENSURE = 3,
  CONT_LOOP = 4
} ContKind;

typedef enum LoopKind {
  LOOP_NONE = 0,
  LOOP_FOREVER = 1,
  LOOP_REPEAT = 2,
  LOOP_RETRY = 3
} LoopKind;

typedef struct ContFrame {
  ContKind kind;
  SzCont cont;
  SzErrorHandler handler;
  SzIo *finalizer;
  void *env;
  LoopKind loop_kind;
  SzIo *loop_inner;
  int64_t loop_left;
  struct ContFrame *next;
} ContFrame;

typedef enum FiberState {
  FIB_READY = 1,
  FIB_SLEEP,
  FIB_QWAIT,
  FIB_DWAIT,
  FIB_POLL,
  FIB_JOIN,
  FIB_FWAIT,
  FIB_DONE,
  FIB_CANCELLED
} FiberState;

typedef enum JoinKind {
  JOIN_NONE = 0,
  JOIN_RACE = 1,
  JOIN_BOTH = 2,
  JOIN_TIMEOUT = 3,
  JOIN_CANCEL_WAIT = 4 /* winner settled; wait for the loser's finalizers */
} JoinKind;

typedef struct Fiber {
  ContFrame *stack;
  SzIo *cur;
  FiberState state;
  int64_t wake_at;
  int poll_fd;
  int poll_events;
  SzQueue *qwait;
  SzDeferred *dwait;
  struct Fiber *parent;
  JoinKind join_kind;
  int child_slot; /* 0 left, 1 right */
  struct Fiber *children[2];
  void *child_val[2];
  SzError *child_err[2];
  int children_settled;
  int win_slot;       /* JOIN_CANCEL_WAIT: child_val slot to resume with */
  SzError *wait_err;  /* JOIN_CANCEL_WAIT: fail with this instead */
  int result_ok;
  int cancelling; /* cancellation cleanup can park like normal IO */
  void *result_value;
  SzError *result_error;
  int ui_callback; /* 1 scoped child; 2 handler with no public handle */
  int forked; /* 1 if created by Fiber.fork */
  void *join_waiters; /* Fiber* list parked on Fiber.join / interrupt */
  struct Fiber *fwait; /* target when state is FIB_FWAIT */
  int fwait_join; /* 1 join (value/error), 0 interrupt (Unit on settle) */
  struct Fiber *forked_next;
  struct Fiber *ready_next;
  struct Fiber *wait_next;
  struct Fiber *all_next;
  int32_t pct_prio; /* higher wins; PCT demotion goes below every assigned prio */
  int32_t ordinal;  /* creation order across the probe run */
  int spin; /* 1: a structural node set cur; step it in the same scheduler step */
} Fiber;

enum {
  SZ_PCT_D_MIN = 2,
  SZ_PCT_D_MAX = 5,
  SZ_PCT_K_MAX = 7,
  SZ_PCT_STEP_BOUND = 16
};

typedef struct Sched {
  Fiber *ready_head;
  Fiber *ready_tail;
  Fiber *sleepers;
  Fiber *pollers;
  Fiber *root;
  Fiber *current;
  Fiber *previous;
  Fiber *forked_live;
  Fiber *all_fibers;
  int sched_armed;   /* 1 when SCUZZ_SCHED_SEED is set */
  int32_t sched_rng; /* Lehmer/MINSTD state in 1..2147483646 */
  int pct_d;         /* race-depth bound (2..5) */
  int pct_k;         /* change-points used (0..7) */
  int32_t pct_low;   /* next demotion priority (0, -1, -2, ...) */
  int pct_contention; /* 1-based count of ready_count>1 picks */
  int preemptions;
  int preemption_limit;
  int pct_change[SZ_PCT_K_MAX];
  int32_t *replay; /* recorded picks for this run */
  int replay_n;         /* recorded pick count; 0 = no replay */
  int32_t replay_fibers; /* cumulative fiber count the segment recorded */
  int drift_step;       /* contention step where replay diverged */
  int32_t drift_want;   /* recorded fiber missing at drift_step */
  int32_t *pick_log; /* picks made this run */
  int pick_cap;
  int pick_n;
  int bounded;       /* 1 under the fake clock: step and spin limits apply */
  int signal_owner;
  int interrupted;
  char pick_name[64];
} Sched;

static Sched *g_sched = NULL;
static int32_t g_fiber_ordinal; /* next fiber ordinal across the probe run */

enum { SZ_PICK_SEG_MAX = 64 };
static int32_t *g_pick_segs[SZ_PICK_SEG_MAX];
static int g_pick_seg_len[SZ_PICK_SEG_MAX];
static int32_t g_pick_run_fibers[SZ_PICK_SEG_MAX]; /* fiber count per segment */
static char g_pick_seg_name[SZ_PICK_SEG_MAX][96];
static int g_pick_seg_used[SZ_PICK_SEG_MAX];
static int g_pick_seg_n = -1; /* parsed SCUZZ_SCHED_PICKS segments; -1 = unread */
static char g_pick_run_name[64]; /* name for the next IO scheduler */

/* SCUZZ_SCHED_PICKS: per-run replay segments "name fibers:csv;...". Each
 * run_io arms from the segment for its drive name; nameless runs consume
 * nameless segments in order. csv lists the fiber ordinal picked at each
 * contention step; fibers is the cumulative fiber count of the probe run. */
static void pick_parse_env(void) {
  const char *env = getenv("SCUZZ_SCHED_PICKS");
  const char *p = env;
  g_pick_seg_n = 0;
  if (!env || !env[0])
    return;
  while (p && g_pick_seg_n < SZ_PICK_SEG_MAX) {
    char *end = strchr(p, ';');
    size_t n = end ? (size_t)(end - p) : strlen(p);
    char *seg = malloc(n + 1);
    char *csv;
    char *sp;
    int len = 0;
    if (!seg)
      sz_panic("cannot allocate scheduler replay");
    memcpy(seg, p, n);
    seg[n] = 0;
    sp = strchr(seg, ' ');
    csv = sp ? strchr(sp + 1, ':') : NULL;
    if (sp) {
      size_t nn = (size_t)(sp - seg);
      if (nn >= sizeof g_pick_seg_name[0])
        sz_panic("scheduler replay name exceeds limit");
      memcpy(g_pick_seg_name[g_pick_seg_n], seg, nn);
      g_pick_seg_name[g_pick_seg_n][nn] = 0;
      if (strcmp(g_pick_seg_name[g_pick_seg_n], "-") == 0)
        g_pick_seg_name[g_pick_seg_n][0] = 0;
    } else {
      g_pick_seg_name[g_pick_seg_n][0] = 0;
    }
    g_pick_run_fibers[g_pick_seg_n] = 0;
    if (sp) {
      char *tail;
      errno = 0;
      long fibers = strtol(sp + 1, &tail, 10);
      if (!csv || tail == sp + 1 || tail != csv || errno || fibers < 0 ||
          fibers > INT32_MAX)
        sz_panic("invalid scheduler replay fiber count");
      g_pick_run_fibers[g_pick_seg_n] = (int32_t)fibers;
    }
    csv = csv ? csv + 1 : seg;
    g_pick_segs[g_pick_seg_n] = malloc((n + 1) * sizeof(int32_t));
    if (!g_pick_segs[g_pick_seg_n])
      sz_panic("cannot allocate scheduler replay picks");
    while (1) {
      char *comma;
      errno = 0;
      long v = strtol(csv, &comma, 10);
      if (comma == csv) {
        if (strcmp(csv, "-") == 0 && len == 0)
          break;
        sz_panic("invalid scheduler replay pick");
      }
      if (errno || v <= 0 || v > INT32_MAX || (*comma && *comma != ','))
        sz_panic("invalid scheduler replay pick");
      g_pick_segs[g_pick_seg_n][len++] = (int32_t)v;
      if (*comma != ',')
        break;
      csv = comma + 1;
    }
    g_pick_seg_len[g_pick_seg_n] = len;
    g_pick_seg_used[g_pick_seg_n] = 0;
    g_pick_seg_n++;
    free(seg);
    p = end ? end + 1 : NULL;
  }
  if (p && p[0])
    sz_panic("scheduler replay segment count exceeds limit");
}

void sz_sched_set_pick_name(const char *name) {
  if (name && strlen(name) >= sizeof g_pick_run_name)
    sz_panic("scheduler pick name exceeds limit");
  snprintf(g_pick_run_name, sizeof g_pick_run_name, "%s", name ? name : "");
}

void sz_sched_picks_probe_reset(void) {
  const char *path = getenv("SCUZZ_SCHED_PICKS_DUMP");
  FILE *f;
  for (int i = 0; i < SZ_PICK_SEG_MAX; i++) {
    free(g_pick_segs[i]);
    g_pick_segs[i] = NULL;
  }
  g_fiber_ordinal = 0;
  g_pick_seg_n = -1;
  g_pick_run_name[0] = 0;
  if (path && path[0]) {
    f = fopen(path, "w");
    if (!f)
      sz_panic("cannot open scheduler picks evidence");
    if (fclose(f) != 0)
      sz_panic("cannot close scheduler picks evidence");
  }
  path = getenv("SCUZZ_SCHED_CHOICES_DUMP");
  if (path && path[0]) {
    f = fopen(path, "w");
    if (!f)
      sz_panic("cannot open scheduler choices evidence");
    if (fclose(f) != 0)
      sz_panic("cannot close scheduler choices evidence");
  }
}

/* Same LCG as `scuzz fuzz` schedule search. */
enum { SZ_LCG_M = 2147483647, SZ_LCG_A = 48271, SZ_LCG_SEED_MOD = 2147483646 };

static int32_t sched_lcg_seed(int32_t seed) {
  int32_t m = seed % SZ_LCG_SEED_MOD;
  if (m < 0)
    m += SZ_LCG_SEED_MOD;
  return m + 1;
}

static int32_t sched_lcg_next(int32_t s) {
  return (int32_t)(((int64_t)s * (int64_t)SZ_LCG_A) % (int64_t)SZ_LCG_M);
}

/* Packed SCUZZ_SCHED_SEED: k = s%8, d = 2+(s/8)%4, rng = s/32.
 * Packed seed decode matches `scuzz fuzz` schedule search.
 * SCUZZ_PCT_D / SCUZZ_PCT_K override the decoded pair when set. */
static void sched_decode_packed(long long packed, int *d, int *k, int32_t *rng) {
  long long s = packed < 0 ? 0 : packed;
  int d_span = SZ_PCT_D_MAX - SZ_PCT_D_MIN + 1;
  *k = (int)(s % (SZ_PCT_K_MAX + 1));
  s /= (SZ_PCT_K_MAX + 1);
  *d = SZ_PCT_D_MIN + (int)(s % d_span);
  s /= d_span;
  *rng = (int32_t)(s % (long long)SZ_LCG_SEED_MOD);
}

static void pct_init_changes(Sched *s) {
  int i;
  int pts[SZ_PCT_STEP_BOUND];
  s->pct_contention = 0;
  s->pct_low = 0;
  if (s->pct_k < 1)
    return;
  for (i = 0; i < SZ_PCT_STEP_BOUND; i++)
    pts[i] = i + 1;
  /* Fisher-Yates uses a fixed draw count so shrinking k keeps priorities. */
  for (i = SZ_PCT_STEP_BOUND - 1; i > 0; i--) {
    int j = (int)(s->sched_rng % (i + 1));
    int tmp = pts[i];
    pts[i] = pts[j];
    pts[j] = tmp;
    s->sched_rng = sched_lcg_next(s->sched_rng);
  }
  for (i = 0; i < s->pct_k && i < SZ_PCT_K_MAX; i++)
    s->pct_change[i] = pts[i];
}

static void sched_arm_from_env(Sched *s) {
  const char *env = getenv("SCUZZ_SCHED_SEED");
  const char *limit = getenv("SCUZZ_PREEMPT_LIMIT");
  const char *d_s;
  const char *k_s;
  int d;
  int k;
  int32_t rng;
  long long packed;
  s->sched_armed = 0;
  s->sched_rng = 1;
  s->pct_d = 0;
  s->pct_k = 0;
  s->pct_low = 0;
  s->pct_contention = 0;
  s->preemption_limit = -1;
  if (limit && limit[0]) {
    char *end;
    long value;
    errno = 0;
    value = strtol(limit, &end, 10);
    if (!s->bounded || errno || end == limit || *end || value < 0 || value > INT_MAX)
      sz_panic("invalid simulation preemption bound");
    s->preemption_limit = (int)value;
    if (!env)
      env = "0";
  }
  if (!env)
    return;
  /* Present (including "0") arms PCT; absent keeps FIFO. */
  s->sched_armed = 1;
  packed = strtoll(env, NULL, 10);
  sched_decode_packed(packed, &d, &k, &rng);
  d_s = getenv("SCUZZ_PCT_D");
  k_s = getenv("SCUZZ_PCT_K");
  if (d_s && d_s[0]) {
    d = atoi(d_s);
    if (!k_s || !k_s[0])
      k = d - 1;
  }
  if (k_s && k_s[0])
    k = atoi(k_s);
  if (d < SZ_PCT_D_MIN)
    d = SZ_PCT_D_MIN;
  if (d > SZ_PCT_D_MAX)
    d = SZ_PCT_D_MAX;
  if (k < 0)
    k = 0;
  if (k > SZ_PCT_K_MAX)
    k = SZ_PCT_K_MAX;
  s->pct_d = d;
  s->pct_k = k;
  s->sched_rng = sched_lcg_seed(rng);
  pct_init_changes(s);
  s->replay_n = 0;
  s->replay_fibers = 0;
  s->drift_step = 0;
  s->drift_want = 0;
  s->pick_n = 0;
  if (g_pick_seg_n < 0)
    pick_parse_env();
  {
    int i;
    for (i = 0; i < g_pick_seg_n; i++) {
      if (g_pick_seg_used[i])
        continue;
      if (strcmp(g_pick_seg_name[i], s->pick_name) != 0)
        continue;
      s->replay_n = g_pick_seg_len[i];
      if (s->replay_n) {
        size_t bytes = (size_t)s->replay_n * sizeof(int32_t);
        s->replay = malloc(bytes);
        if (!s->replay)
          sz_panic("cannot allocate scheduler replay");
        memcpy(s->replay, g_pick_segs[i], bytes);
      }
      s->replay_fibers = g_pick_run_fibers[i];
      g_pick_seg_used[i] = 1;
      break;
    }
  }
}

static ContFrame *cont_push_flatmap(ContFrame *stack, SzCont cont, void *env) {
  ContFrame *f = (ContFrame *)sz_alloc(sizeof(ContFrame));
  f->kind = CONT_FLATMAP;
  f->cont = cont;
  f->handler = NULL;
  f->finalizer = NULL;
  f->env = env;
  f->loop_kind = LOOP_NONE;
  f->loop_inner = NULL;
  f->loop_left = 0;
  f->next = stack;
  return f;
}

static ContFrame *cont_push_handle(ContFrame *stack, SzErrorHandler handler,
                                   void *env) {
  ContFrame *f = (ContFrame *)sz_alloc(sizeof(ContFrame));
  f->kind = CONT_HANDLE;
  f->cont = NULL;
  f->handler = handler;
  f->finalizer = NULL;
  f->env = env;
  f->loop_kind = LOOP_NONE;
  f->loop_inner = NULL;
  f->loop_left = 0;
  f->next = stack;
  return f;
}

static ContFrame *cont_push_ensure(ContFrame *stack, SzIo *finalizer) {
  ContFrame *f = (ContFrame *)sz_alloc(sizeof(ContFrame));
  f->kind = CONT_ENSURE;
  f->cont = NULL;
  f->handler = NULL;
  f->finalizer = finalizer;
  f->env = NULL;
  f->loop_kind = LOOP_NONE;
  f->loop_inner = NULL;
  f->loop_left = 0;
  f->next = stack;
  return f;
}

static ContFrame *cont_push_loop(ContFrame *stack, LoopKind lk, SzIo *inner,
                                int64_t left) {
  ContFrame *f = (ContFrame *)sz_alloc(sizeof(ContFrame));
  f->kind = CONT_LOOP;
  f->cont = NULL;
  f->handler = NULL;
  f->finalizer = NULL;
  f->env = NULL;
  f->loop_kind = lk;
  f->loop_inner = inner;
  f->loop_left = left < 0 ? 0 : left;
  f->next = stack;
  return f;
}

static ContFrame *cont_pop(ContFrame *stack) {
  ContFrame *next = stack->next;
  if (stack->kind == CONT_LOOP)
    sz_release(stack->loop_inner);
  if (stack->kind == CONT_ENSURE)
    sz_release(stack->finalizer);
  if (stack->kind == CONT_FLATMAP || stack->kind == CONT_HANDLE)
    delay_env_drop(stack->env);
  sz_free(stack);
  return next;
}

static void cont_free_all(ContFrame *stack) {
  while (stack)
    stack = cont_pop(stack);
}

/* Attempt success continuation: wrap value as Right. */
static SzIo *attempt_ok(void *value, void *env) {
  (void)env;
  return pure_drop(either_right_drop(value));
}

static SzIo *attempt_err(SzError *err, void *env) {
  (void)env;
  return pure_drop(either_left_drop(err));
}

typedef struct EnsureExit {
  void *value;
  SzError *err;
} EnsureExit;

static SzIo *ensure_after_attempt_ok(void *either_val, void *env) {
  EnsureExit *e = (EnsureExit *)env;
  void *v = e->value;
  SzEither *ex = (SzEither *)either_val;
  sz_free(e);
  if (ex && ex->is_right) {
    sz_either_free(ex);
    return pure_drop(v);
  }
  {
    SzError *err;
    if (ex && !ex->is_right && ex->as.left) {
      err = ex->as.left;
      ex->as.left = NULL;
    } else {
      err = sz_error_new(2, "ensure finalizer failed");
    }
    if (ex)
      sz_either_free(ex);
    sz_release(v);
    return fail_drop(err);
  }
}

static SzIo *ensure_after_attempt_err(void *either_val, void *env) {
  EnsureExit *e = (EnsureExit *)env;
  SzError *orig = e->err;
  SzEither *ex = (SzEither *)either_val;
  sz_free(e);
  if (ex && !ex->is_right && ex->as.left && ex->as.left != orig)
    sz_error_free(ex->as.left);
  if (ex) {
    if (!ex->is_right)
      ex->as.left = NULL;
    sz_either_free(ex);
  }
  return fail_drop(orig);
}

static SzIo *ensure_run_fin_ok(SzIo *fin, void *value) {
  EnsureExit *e = (EnsureExit *)sz_alloc(sizeof(EnsureExit));
  e->value = value;
  e->err = NULL;
  return fm_drop(attempt_drop(fin), ensure_after_attempt_ok, e);
}

static SzIo *ensure_run_fin_err(SzIo *fin, SzError *err) {
  EnsureExit *e = (EnsureExit *)sz_alloc(sizeof(EnsureExit));
  e->value = NULL;
  e->err = err;
  return fm_drop(attempt_drop(fin), ensure_after_attempt_err, e);
}

static SzIo *ignore_then_io(void *ignored, void *env) {
  sz_release(ignored);
  return (SzIo *)env;
}

/* Sequence finalizers LIFO (top of stack first). Takes ownership of ENSURE
 * frames' finalizer pointers. Releases flatMap/handle env like cont_pop.
 * Frees the whole cont stack. */
static SzIo *drain_ensure_finalizers(ContFrame *stack) {
  SzIo *acc = NULL;
  ContFrame *c = stack;
  while (c) {
    ContFrame *next = c->next;
    if (c->kind == CONT_ENSURE && c->finalizer) {
      SzIo *fin = c->finalizer;
      c->finalizer = NULL;
      if (!acc)
        acc = fin;
      else
        acc = fm_drop(acc, ignore_then_io, fin);
    } else if (c->kind == CONT_LOOP)
      sz_release(c->loop_inner);
    else if (c->kind == CONT_FLATMAP || c->kind == CONT_HANDLE)
      delay_env_drop(c->env);
    sz_free(c);
    c = next;
  }
  return acc;
}

/* Transfer unstarted ENSURE finalizers from cur, starting with the innermost.
 * Nested ENSURE nodes use the same order. */
static SzIo *take_unstepped_ensure(SzIo *cur) {
  SzIo *inner;
  SzIo *fin;
  SzIo *acc;
  if (!cur || cur->tag != SZ_IO_ENSURE)
    return NULL;
  inner = cur->as.ensure.inner;
  fin = cur->as.ensure.finalizer;
  if (sz_is_rc(cur) && sz_rc_hdr(cur)->rc > 1) {
    if (fin)
      sz_retain(fin);
  } else {
    cur->as.ensure.finalizer = NULL;
  }
  acc = take_unstepped_ensure(inner);
  if (!acc)
    return fin;
  if (!fin)
    return acc;
  return fm_drop(acc, ignore_then_io, fin);
}

static void ready_enqueue(Sched *s, Fiber *f) {
  if (!f || f->state == FIB_CANCELLED || f->state == FIB_DONE)
    return;
  f->state = FIB_READY;
  f->ready_next = NULL;
  if (!s->ready_tail) {
    s->ready_head = f;
    s->ready_tail = f;
  } else {
    s->ready_tail->ready_next = f;
    s->ready_tail = f;
  }
}

static int ready_count(Sched *s) {
  int n = 0;
  Fiber *f = s->ready_head;
  while (f) {
    n++;
    f = f->ready_next;
  }
  return n;
}

/* FIFO unlink of the head. */
static Fiber *ready_dequeue_fifo(Sched *s) {
  Fiber *f = s->ready_head;
  if (!f)
    return NULL;
  s->ready_head = f->ready_next;
  if (!s->ready_head)
    s->ready_tail = NULL;
  f->ready_next = NULL;
  return f;
}

static void ready_remove(Sched *s, Fiber *f);

static Fiber *ready_highest(Sched *s) {
  Fiber *best = s->ready_head;
  Fiber *f;
  if (!best)
    return NULL;
  for (f = best->ready_next; f; f = f->ready_next) {
    if (f->pct_prio > best->pct_prio)
      best = f;
  }
  return best;
}

static int pct_is_change(const Sched *s, int step) {
  int i;
  for (i = 0; i < s->pct_k && i < SZ_PCT_K_MAX; i++) {
    if (s->pct_change[i] == step)
      return 1;
  }
  return 0;
}

/* Append this run's recorded picks to SCUZZ_SCHED_PICKS_DUMP:
 * "name fibers:csv" or "name fibers:-" when no contention ran. */
static void sched_pick_log_flush(const Sched *s) {
  const char *path = getenv("SCUZZ_SCHED_PICKS_DUMP");
  FILE *f;
  int i;
  if (!path || !path[0])
    return;
  f = fopen(path, "a");
  if (!f)
    sz_panic("cannot append scheduler picks evidence");
  fprintf(f, "%s %d:", s->pick_name[0] ? s->pick_name : "-",
          (int)g_fiber_ordinal);
  if (s->pick_n <= 0) {
    fprintf(f, "-");
  } else {
    for (i = 0; i < s->pick_n; i++)
      fprintf(f, "%s%d", i ? "," : "", (int)s->pick_log[i]);
  }
  fprintf(f, "\n");
  if (ferror(f)) {
    fclose(f);
    sz_panic("cannot write scheduler picks evidence");
  }
  if (fclose(f) != 0)
    sz_panic("cannot close scheduler picks evidence");
}

static Fiber *ready_find_ordinal(Sched *s, int32_t ord) {
  Fiber *f;
  for (f = s->ready_head; f; f = f->ready_next)
    if (f->ordinal == ord)
      return f;
  return NULL;
}

static Fiber *ready_previous(const Sched *s) {
  Fiber *f;
  for (f = s->ready_head; f; f = f->ready_next)
    if (f == s->previous)
      return f;
  return NULL;
}

/* Record every permitted choice before the scheduler removes a fiber. */
static void sched_choices(const Sched *s, int end, int steps, int ok) {
  const char *path = getenv("SCUZZ_SCHED_CHOICES_DUMP");
  FILE *out;
  Fiber *f;
  if (!path || !path[0])
    return;
  out = fopen(path, "a");
  if (!out)
    sz_panic("cannot append scheduler choices evidence");
  if (end) {
    fprintf(out, "end %s %d %d %d %d %d\n",
            s->pick_name[0] ? s->pick_name : "-", s->pct_contention,
            steps, (int)g_fiber_ordinal, ok, s->bounded);
    fprintf(out, "preempt-end %s %d %d\n",
            s->pick_name[0] ? s->pick_name : "-", s->preemptions,
            s->preemption_limit);
  } else {
    Fiber *previous = ready_previous(s);
    fprintf(out, "choice %s %d", s->pick_name[0] ? s->pick_name : "-",
            s->pct_contention);
    for (f = s->ready_head; f; f = f->ready_next)
      if (!previous || s->preemption_limit < 0 ||
          s->preemptions < s->preemption_limit || f == previous)
        fprintf(out, " %d", (int)f->ordinal);
    fputc('\n', out);
    fprintf(out, "preempt %s %d %d %d %d\n",
            s->pick_name[0] ? s->pick_name : "-", s->pct_contention,
            previous ? (int)previous->ordinal : 0, s->preemptions,
            s->preemption_limit);
  }
  if (ferror(out)) {
    fclose(out);
    sz_panic("cannot write scheduler choices evidence");
  }
  if (fclose(out) != 0)
    sz_panic("cannot close scheduler choices evidence");
}

/* Pick next ready fiber: FIFO when disarmed or n<=1; else PCT (highest prio,
 * with at most k inversions at pre-drawn contention steps). A recorded pick
 * segment pins the choice at each contention step it covers; a recorded
 * fiber that is not ready marks drift. */
static Fiber *ready_dequeue(Sched *s) {
  Fiber *f;
  Fiber *previous;
  int n;
  if (!s->ready_head)
    return NULL;
  if (!s->sched_armed)
    return ready_dequeue_fifo(s);
  n = ready_count(s);
  if (n <= 1)
    return ready_dequeue_fifo(s);
  s->pct_contention++;
  previous = ready_previous(s);
  sched_choices(s, 0, 0, 0);
  if (pct_is_change(s, s->pct_contention)) {
    f = ready_highest(s);
    if (f) {
      s->pct_low--;
      f->pct_prio = s->pct_low;
    }
  }
  if (s->pct_contention <= s->replay_n) {
    int32_t want = s->replay[s->pct_contention - 1];
    f = ready_find_ordinal(s, want);
    if (!f || (previous && s->preemption_limit >= 0 &&
               s->preemptions >= s->preemption_limit && f != previous)) {
      s->drift_step = s->pct_contention;
      s->drift_want = want;
      return NULL;
    }
  } else if (previous && s->preemption_limit >= 0 &&
             s->preemptions >= s->preemption_limit) {
    f = previous;
  } else {
    f = ready_highest(s);
  }
  if (previous && f != previous)
    s->preemptions++;
  const char *dump = getenv("SCUZZ_SCHED_PICKS_DUMP");
  if (dump && dump[0]) {
    if (s->pick_n == s->pick_cap) {
      int cap = s->pick_cap ? s->pick_cap * 2 : 32;
      int32_t *picks = realloc(s->pick_log, (size_t)cap * sizeof(int32_t));
      if (!picks)
        sz_panic("cannot allocate scheduler picks evidence");
      s->pick_log = picks;
      s->pick_cap = cap;
    }
    s->pick_log[s->pick_n++] = f->ordinal;
  }
  ready_remove(s, f);
  return f;
}

static void ready_remove(Sched *s, Fiber *f) {
  Fiber **pp;
  Fiber *prev;
  if (!f)
    return;
  pp = &s->ready_head;
  prev = NULL;
  while (*pp) {
    if (*pp == f) {
      *pp = f->ready_next;
      if (s->ready_tail == f)
        s->ready_tail = prev;
      f->ready_next = NULL;
      return;
    }
    prev = *pp;
    pp = &(*pp)->ready_next;
  }
}

static void sleeper_add(Sched *s, Fiber *f) {
  f->wait_next = s->sleepers;
  s->sleepers = f;
}

static void sleeper_remove(Sched *s, Fiber *f) {
  Fiber **pp = &s->sleepers;
  while (*pp) {
    if (*pp == f) {
      *pp = f->wait_next;
      f->wait_next = NULL;
      return;
    }
    pp = &(*pp)->wait_next;
  }
}

static void queue_waiter_add(SzQueue *q, Fiber *f) {
  Fiber **pp = (Fiber **)&q->waiters;
  f->wait_next = NULL;
  while (*pp)
    pp = &(*pp)->wait_next;
  *pp = f;
}

static void queue_waiter_remove(SzQueue *q, Fiber *f) {
  Fiber **pp = (Fiber **)&q->waiters;
  while (*pp) {
    if (*pp == f) {
      *pp = f->wait_next;
      f->wait_next = NULL;
      return;
    }
    pp = &(*pp)->wait_next;
  }
}

static void def_waiter_add(SzDeferred *d, Fiber *f) {
  Fiber **pp = (Fiber **)&d->waiters;
  f->wait_next = NULL;
  while (*pp)
    pp = &(*pp)->wait_next;
  *pp = f;
}

static void def_waiter_remove(SzDeferred *d, Fiber *f) {
  Fiber **pp = (Fiber **)&d->waiters;
  while (*pp) {
    if (*pp == f) {
      *pp = f->wait_next;
      f->wait_next = NULL;
      return;
    }
    pp = &(*pp)->wait_next;
  }
}

static void poller_add(Sched *s, Fiber *f) {
  f->wait_next = s->pollers;
  s->pollers = f;
}

static void poller_remove(Sched *s, Fiber *f) {
  Fiber **pp = &s->pollers;
  while (*pp) {
    if (*pp == f) {
      *pp = f->wait_next;
      f->wait_next = NULL;
      return;
    }
    pp = &(*pp)->wait_next;
  }
}

static void forked_live_add(Sched *s, Fiber *f) {
  f->forked_next = s->forked_live;
  s->forked_live = f;
}

static void forked_live_remove(Sched *s, Fiber *f) {
  Fiber **pp = &s->forked_live;
  while (*pp) {
    if (*pp == f) {
      *pp = f->forked_next;
      f->forked_next = NULL;
      return;
    }
    pp = &(*pp)->forked_next;
  }
}

static void fiber_join_waiter_add(Fiber *target, Fiber *w) {
  w->wait_next = (Fiber *)target->join_waiters;
  target->join_waiters = w;
}

static void fiber_join_waiter_remove(Fiber *target, Fiber *w) {
  Fiber **pp;
  if (!target)
    return;
  pp = (Fiber **)&target->join_waiters;
  while (*pp) {
    if (*pp == w) {
      *pp = w->wait_next;
      w->wait_next = NULL;
      return;
    }
    pp = &(*pp)->wait_next;
  }
}

static SzError *fiber_interrupt_err(void) {
  return sz_error_new(9, "fiber interrupted");
}

static SzError *error_copy_or_interrupt(SzError *err) {
  if (!err)
    return fiber_interrupt_err();
  sz_retain(err);
  return err;
}

static SzError *deferred_copy_error(SzDeferred *d) {
  return d->error ? error_copy_or_interrupt(d->error)
                  : sz_error_new(1, "deferred failed");
}

/* Unique parent: take the slot. Shared parent (loop template): retain.
 * A raw (non-RC) env is single-use state that its continuation frees. Take
 * it even from a shared parent so a later release of the parent does not
 * touch freed memory. */
static void *io_slot_child(SzIo *parent, void **slot) {
  void *e = *slot;
  if (!e)
    return NULL;
  if (parent && sz_is_rc(parent) && sz_rc_hdr(parent)->rc > 1 && sz_is_rc(e)) {
    sz_retain(e);
    return e;
  }
  *slot = NULL;
  return e;
}

static SzIo *io_child(SzIo *parent, SzIo **slot) {
  return (SzIo *)io_slot_child(parent, (void **)slot);
}

static void fiber_set_cur(Fiber *f, SzIo *next) {
  SzIo *old = f->cur;
  f->cur = next;
  if (old != next)
    sz_release(old);
}

/* A structural node (pure, flatMap, handleErrorWith, attempt, ensure, loop
 * entry) costs no scheduler step: the fiber keeps running until the next
 * effect. Other fibers see one step per effect, so the interleaving depends
 * on the effect sequence and not on how many combinators produced it. A
 * fiber that is not the current one (a parent resumed by its child) goes to
 * the ready queue. */
static void fiber_yield(Sched *s, Fiber *f) {
  if (s->current == f && f->state == FIB_READY) {
    f->spin = 1;
    return;
  }
  ready_enqueue(s, f);
}

/* Retain so the run result does not alias a live slot. */
static void fiber_set_pure_retained(Fiber *f, void *value) {
  sz_retain(value);
  fiber_set_cur(f, pure_drop(value));
}

static Fiber *fiber_new(SzIo *cur, Fiber *parent, JoinKind jk, int slot) {
  Fiber *f = (Fiber *)sz_alloc_zero(sizeof(Fiber));
  f->cur = cur;
  f->state = FIB_READY;
  f->parent = parent;
  f->ui_callback = parent && parent->ui_callback ? 1 : 0;
  f->join_kind = jk;
  f->child_slot = slot;
  f->ordinal = ++g_fiber_ordinal;
  if (g_sched) {
    f->all_next = g_sched->all_fibers;
    g_sched->all_fibers = f;
    if (g_sched->sched_armed) {
      g_sched->sched_rng = sched_lcg_next(g_sched->sched_rng);
      f->pct_prio = g_sched->sched_rng;
    }
  }
  return f;
}

static void fiber_resume_value(Sched *s, Fiber *f, void *value);
static void fiber_fail(Sched *s, Fiber *f, SzError *err);
static void fiber_wake_joiners(Sched *s, Fiber *target, int ok, void *val,
                               SzError *err);
static void fiber_settle_cancelled(Sched *s, Fiber *f);

static void fiber_clear_qwait(Fiber *f) {
  if (!f->qwait)
    return;
  sz_release(f->qwait);
  f->qwait = NULL;
}

static void fiber_restore_queue_item(Fiber *f) {
  SzQueue *q = f->qwait;
  void *value;
  if (!q)
    return;
  if (f->state == FIB_QWAIT)
    queue_waiter_remove(q, f);
  else if (f->cur && f->cur->tag == SZ_IO_PURE) {
    value = f->cur->as.pure_value;
    f->cur->as.pure_value = NULL;
    if (value) {
      if (q->waiters)
        sz_fiber_wake_queue(q, value);
      else
        sz_queue_enqueue(q, value);
    }
  }
  fiber_clear_qwait(f);
}

static void fiber_cancel(Sched *s, Fiber *f) {
  SzIo *cleanup;
  Fiber *nested;
  if (!f || f->state == FIB_DONE || f->state == FIB_CANCELLED ||
      f->cancelling)
    return;
  ready_remove(s, f);
  if (f->state == FIB_SLEEP)
    sleeper_remove(s, f);
  if (f->qwait)
    fiber_restore_queue_item(f);
  if (f->state == FIB_DWAIT && f->dwait) {
    def_waiter_remove(f->dwait, f);
    sz_release(f->dwait);
    f->dwait = NULL;
  }
  if (f->state == FIB_POLL)
    poller_remove(s, f);
  if (f->state == FIB_FWAIT && f->fwait)
    fiber_join_waiter_remove(f->fwait, f);
  if (f->wait_err) {
    sz_error_free(f->wait_err);
    f->wait_err = NULL;
  }
  f->join_kind = JOIN_NONE;
  if (f->children[0])
    fiber_cancel(s, f->children[0]);
  if (f->children[1])
    fiber_cancel(s, f->children[1]);
  nested = s->forked_live;
  while (nested) {
    Fiber *next = nested->forked_next;
    if (nested->parent == f)
      fiber_cancel(s, nested);
    nested = next;
  }
  {
    SzIo *from_cur = sz_testrt_skip_unstepped_ensure()
                         ? NULL
                         : take_unstepped_ensure(f->cur);
    SzIo *from_stack = drain_ensure_finalizers(f->stack);
    f->stack = NULL;
    if (sz_testrt_oracles_armed() && !from_cur && f->cur &&
        f->cur->tag == SZ_IO_ENSURE && f->cur->as.ensure.finalizer) {
      fprintf(stderr, "scuzz: skipped finalizer: cancel did not run IO.ensure\n");
      sz_panic("skipped finalizer: cancel did not run IO.ensure");
    }
    if (from_cur && from_stack)
      cleanup = fm_drop(from_cur, ignore_then_io, from_stack);
    else
      cleanup = from_cur ? from_cur : from_stack;
  }
  fiber_set_cur(f, cleanup);
  if (cleanup) {
    f->cancelling = 1;
    ready_enqueue(s, f);
  } else {
    fiber_settle_cancelled(s, f);
  }
}

static void fiber_wake_joiners(Sched *s, Fiber *target, int ok, void *val,
                               SzError *err) {
  Fiber *w;
  if (!target)
    return;
  w = (Fiber *)target->join_waiters;
  target->join_waiters = NULL;
  while (w) {
    Fiber *next = w->wait_next;
    int want_join = w->fwait_join;
    w->wait_next = NULL;
    w->fwait = NULL;
    if (w->state == FIB_FWAIT) {
      if (!want_join) {
        fiber_set_cur(w, pure_drop(NULL));
        ready_enqueue(s, w);
      } else if (ok) {
        fiber_set_pure_retained(w, val);
        ready_enqueue(s, w);
      } else {
        fiber_fail(s, w, error_copy_or_interrupt(err));
      }
    }
    w = next;
  }
}

static void parent_after_cancel_wait(Sched *s, Fiber *p) {
  SzError *err = p->wait_err;
  p->join_kind = JOIN_NONE;
  p->wait_err = NULL;
  if (err) {
    fiber_fail(s, p, err);
    return;
  }
  p->state = FIB_READY;
  fiber_set_pure_retained(p, p->child_val[p->win_slot]);
  ready_enqueue(s, p);
}

static void fiber_settle_cancelled(Sched *s, Fiber *f) {
  Fiber *p = f->parent;
  f->state = FIB_CANCELLED;
  f->cancelling = 0;
  f->result_ok = 0;
  if (!f->result_error)
    f->result_error = fiber_interrupt_err();
  if (f->forked)
    forked_live_remove(s, f);
  fiber_wake_joiners(s, f, 0, NULL, f->result_error);
  if (p && p->join_kind == JOIN_CANCEL_WAIT && p->state == FIB_JOIN &&
      p->children[f->child_slot] == f)
    parent_after_cancel_wait(s, p);
}

/* Cancel the loser. The parent resumes after the loser's finalizers run, so
 * `race`, `timeout`, and `both` return only when no child is still active.
 * Returns 1 when the parent waits. */
static int cancel_sibling_then(Sched *s, Fiber *p, int slot, SzError *err) {
  Fiber *sib = p->children[1 - slot];
  if (sib)
    fiber_cancel(s, sib);
  if (sib && sib->cancelling) {
    p->join_kind = JOIN_CANCEL_WAIT;
    p->win_slot = slot;
    p->wait_err = err;
    return 1;
  }
  p->join_kind = JOIN_NONE;
  if (err) {
    fiber_fail(s, p, err);
    return 1;
  }
  return 0;
}

static void join_child_done(Sched *s, Fiber *child, int ok, void *val,
                            SzError *err) {
  Fiber *p = child->parent;
  int slot;
  if (!p || p->state == FIB_CANCELLED || p->state == FIB_DONE)
    return;
  slot = child->child_slot;
  if (slot < 0 || slot > 1 || p->children[slot] != child)
    return;
  p->child_val[slot] = val;
  p->child_err[slot] = err;
  p->children_settled += 1;

  if (p->join_kind == JOIN_RACE) {
    if (ok) {
      if (cancel_sibling_then(s, p, slot, NULL))
        return;
      p->state = FIB_READY;
      fiber_set_pure_retained(p, val);
      ready_enqueue(s, p);
      return;
    }
    if (p->children_settled >= 2) {
      SzError *e0 = p->child_err[0];
      SzError *e1 = p->child_err[1];
      SzError *out = e1 ? e1 : e0;
      p->join_kind = JOIN_NONE;
      if (out)
        fiber_fail(s, p, error_copy_or_interrupt(out));
      else
        fiber_fail(s, p, sz_error_new(6, "race both failed"));
    }
    return;
  }

  if (p->join_kind == JOIN_TIMEOUT) {
    SzError *out = NULL;
    if (slot == 0)
      out = sz_error_new(1, "timeout");
    else if (!ok)
      out = err ? error_copy_or_interrupt(err)
                : sz_error_new(1, "timeout inner failed");
    if (cancel_sibling_then(s, p, slot, out))
      return;
    p->state = FIB_READY;
    fiber_set_pure_retained(p, val);
    ready_enqueue(s, p);
    return;
  }

  if (p->join_kind == JOIN_BOTH) {
    if (!ok) {
      cancel_sibling_then(s, p, slot,
                          err ? error_copy_or_interrupt(err)
                              : sz_error_new(7, "both failed"));
      return;
    }
    if (p->children_settled >= 2) {
      p->join_kind = JOIN_NONE;
      p->state = FIB_READY;
      fiber_set_cur(p, pure_drop(sz_pair_new(p->child_val[0], p->child_val[1])));
      ready_enqueue(s, p);
    }
  }
}

static void fiber_finish(Sched *s, Fiber *f, int ok, void *val, SzError *err) {
  if (f->state == FIB_CANCELLED)
    return;
  fiber_clear_qwait(f);
  if (f->cancelling) {
    cont_free_all(f->stack);
    f->stack = NULL;
    fiber_set_cur(f, NULL);
    if (err)
      sz_error_free(err);
    fiber_settle_cancelled(s, f);
    return;
  }
  cont_free_all(f->stack);
  f->stack = NULL;
  fiber_set_cur(f, NULL);
  f->state = FIB_DONE;
  f->result_ok = ok;
  f->result_value = val;
  f->result_error = err;
  if (f->forked)
    forked_live_remove(s, f);
  fiber_wake_joiners(s, f, ok, val, err);
  if (f->parent && f->parent->join_kind != JOIN_NONE)
    join_child_done(s, f, ok, val, err);
}

static void fiber_resume_value(Sched *s, Fiber *f, void *value) {
  ContFrame *stack = f->stack;
  while (stack && stack->kind == CONT_HANDLE)
    stack = cont_pop(stack);
  f->stack = stack;
  if (!stack) {
    fiber_finish(s, f, 1, value, NULL);
    return;
  }
  if (stack->kind == CONT_LOOP) {
    if (stack->loop_kind == LOOP_FOREVER ||
        (stack->loop_kind == LOOP_REPEAT && stack->loop_left > 0)) {
      if (stack->loop_kind == LOOP_REPEAT)
        stack->loop_left--;
      sz_release(value);
      if (f->cur != stack->loop_inner)
        sz_retain(stack->loop_inner);
      fiber_set_cur(f, stack->loop_inner);
      if (!f->cur) {
        fiber_finish(s, f, 0, NULL, sz_error_new(5, "loop inner is null"));
        return;
      }
      fiber_yield(s, f);
      return;
    }
    f->stack = cont_pop(stack);
    fiber_resume_value(s, f, value);
    return;
  }
  if (stack->kind == CONT_ENSURE) {
    SzIo *fin = stack->finalizer;
    stack->finalizer = NULL;
    f->stack = cont_pop(stack);
    fiber_set_cur(f, ensure_run_fin_ok(fin, value));
    fiber_yield(s, f);
    return;
  }
  {
    SzCont cont = stack->cont;
    void *env = stack->env;
    SzIo *next;
    int env_rc = sz_is_rc(env);
    stack->env = NULL;
    f->stack = cont_pop(stack);
    next = cont(value, env);
    if (env_rc)
      sz_release(env);
    fiber_set_cur(f, next);
    if (!f->cur) {
      fiber_finish(s, f, 0, NULL,
                   sz_error_new(2, "flatMap continuation returned null"));
      return;
    }
    fiber_yield(s, f);
  }
}

static void fiber_fail(Sched *s, Fiber *f, SzError *err) {
  ContFrame *stack = f->stack;
  while (stack) {
    if (stack->kind == CONT_HANDLE) {
      SzErrorHandler handler = stack->handler;
      void *env = stack->env;
      SzIo *next;
      int env_rc = sz_is_rc(env);
      stack->env = NULL;
      f->stack = cont_pop(stack);
      next = handler(err, env);
      if (env_rc)
        sz_release(env);
      fiber_set_cur(f, next);
      if (!f->cur) {
        fiber_finish(s, f, 0, NULL,
                     sz_error_new(2, "error handler returned null"));
        return;
      }
      ready_enqueue(s, f);
      return;
    }
    if (stack->kind == CONT_ENSURE) {
      SzIo *fin = stack->finalizer;
      stack->finalizer = NULL;
      f->stack = cont_pop(stack);
      fiber_set_cur(f, ensure_run_fin_err(fin, err));
      ready_enqueue(s, f);
      return;
    }
    if (stack->kind == CONT_LOOP && stack->loop_kind == LOOP_RETRY &&
        stack->loop_left > 0) {
      stack->loop_left--;
      if (err)
        sz_error_free(err);
      if (f->cur != stack->loop_inner)
        sz_retain(stack->loop_inner);
      fiber_set_cur(f, stack->loop_inner);
      if (!f->cur) {
        fiber_finish(s, f, 0, NULL, sz_error_new(5, "retry inner is null"));
        return;
      }
      ready_enqueue(s, f);
      return;
    }
    stack = cont_pop(stack);
    f->stack = stack;
  }
  fiber_finish(s, f, 0, NULL, err);
}

int sz_fiber_wake_queue(SzQueue *q, void *value) {
  Fiber *f;
  Sched *s = g_sched;
  if (!q || !s)
    return 0;
  while (q->waiters) {
    f = (Fiber *)q->waiters;
    q->waiters = f->wait_next;
    f->wait_next = NULL;
    if (f->state == FIB_CANCELLED) {
      sz_release(q);
      continue;
    }
    f->state = FIB_READY;
    /* Keep qwait until take completes. Cancel can restore the item. */
    fiber_set_cur(f, pure_drop(value));
    ready_enqueue(s, f);
    return 1;
  }
  return 0;
}

int sz_queue_cancel_ready_handoff(SzQueue *q, void *value) {
  Fiber *f;
  Sched *s = g_sched;
  if (!q || !s || !value || !q->waiters)
    return 0;
  sz_retain(value);
  if (!sz_fiber_wake_queue(q, value)) {
    sz_release(value);
    return 0;
  }
  for (f = s->all_fibers; f; f = f->all_next) {
    if (f->qwait == q && f->state == FIB_READY)
      break;
  }
  if (!f)
    return 0;
  fiber_cancel(s, f);
  return 1;
}

void sz_fiber_wake_deferred(SzDeferred *d) {
  Sched *s = g_sched;
  Fiber *f;
  if (!d || !s)
    return;
  while (d->waiters) {
    f = (Fiber *)d->waiters;
    d->waiters = f->wait_next;
    f->wait_next = NULL;
    f->dwait = NULL;
    if (f->state == FIB_CANCELLED) {
      sz_release(d);
      continue;
    }
    f->state = FIB_READY;
    if (!d->ok)
      fiber_set_cur(f, fail_drop(deferred_copy_error(d)));
    else
      fiber_set_pure_retained(f, d->value);
    ready_enqueue(s, f);
    sz_release(d);
  }
}

static void park_sleep(Sched *s, Fiber *f, int64_t ms) {
  int64_t now = sz_clock_monotonic_ms_sync();
  int64_t add = ms < 0 ? 0 : ms;
  /* Saturate. Signed add of a large sleep is undefined. */
  if (add > 0 && now > INT64_MAX - add)
    f->wake_at = INT64_MAX;
  else
    f->wake_at = now + add;
  f->state = FIB_SLEEP;
  fiber_set_cur(f, NULL);
  sleeper_add(s, f);
}

static int step_node(Sched *s, Fiber *f);

/* One scheduler step: run structural nodes until the fiber reaches an
 * effect, forks, parks, or finishes. Simulation bounds the spin so a pure
 * zero-delay loop fails the probe the same way a stepped one does. */
static int step_fiber(Sched *s, Fiber *f) {
  long spins = 0;
  for (;;) {
    int r;
    f->spin = 0;
    r = step_node(s, f);
    if (!f->spin)
      return r;
    if (s->bounded && ++spins > 1000000)
      sz_panic("simulation exceeds 1000000 scheduler steps");
  }
}

static int step_node(Sched *s, Fiber *f) {
  SzIo *cur;
  if (f->state == FIB_CANCELLED || f->state == FIB_DONE || f->state == FIB_JOIN ||
      f->state == FIB_FWAIT)
    return 0;
  cur = f->cur;
  if (!cur) {
    fiber_finish(s, f, 0, NULL, sz_error_new(1, "null IO"));
    return 0;
  }
  switch (cur->tag) {
  case SZ_IO_PURE:
    fiber_clear_qwait(f);
    sz_retain(cur->as.pure_value);
    fiber_resume_value(s, f, cur->as.pure_value);
    return 0;
  case SZ_IO_DELAY: {
    void *env = cur->as.delay.env;
    int steal = 0;
    /* The thunk borrows env. A unique delay transfers a non-box environment
     * to the runner, which releases it after the thunk. Shared delays and
     * box environments keep it on the node. */
    if (!(sz_is_rc(cur) && sz_rc_hdr(cur)->rc > 1) &&
        !(sz_is_rc(env) && sz_rc_hdr(env)->kind == SZ_RC_BOX)) {
      cur->as.delay.env = NULL;
      steal = 1;
    }
    {
      void *value = cur->as.delay.thunk(env);
      const char *fault;
      if (steal)
        delay_env_drop(env);
      fault = sz_testrt_fault_take_msg();
      if (fault) {
        sz_release(value);
        fiber_fail(s, f, sz_error_new(8, fault));
        return 0;
      }
      fiber_set_cur(f, pure_drop(value));
    }
    ready_enqueue(s, f);
    return 0;
  }
  case SZ_IO_PRINTLN: {
    const char *str = sz_string_cstr(cur->as.println);
    if (sz_testrt_sys_is_fake())
      sz_testrt_stdout_append(str);
    fputs(str, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    fiber_set_cur(f, pure_drop(NULL));
    ready_enqueue(s, f);
    return 0;
  }
  case SZ_IO_SLEEP_MS: {
    char buf[48];
    snprintf(buf, sizeof buf, "io.sleep ms=%lld",
             (long long)cur->as.sleep_ms);
    sz_effect_log(buf);
    park_sleep(s, f, cur->as.sleep_ms);
    return 0;
  }
  case SZ_IO_FAIL: {
    SzError *err = cur->as.fail;
    if (err)
      sz_retain(err);
    else
      err = sz_error_new(3, "unknown failure");
    fiber_fail(s, f, err);
    /* Error conversion does not add a scheduler choice. */
    if (f->state == FIB_READY && f->cur) {
      ready_remove(s, f);
      fiber_yield(s, f);
    }
    return 0;
  }
  case SZ_IO_FLATMAP: {
    SzIo *inner = io_child(cur, &cur->as.flatmap.inner);
    f->stack =
        cont_push_flatmap(f->stack, cur->as.flatmap.cont,
                          io_slot_child(cur, &cur->as.flatmap.env));
    fiber_set_cur(f, inner);
    if (!f->cur) {
      fiber_finish(s, f, 0, NULL, sz_error_new(5, "flatMap inner is null"));
      return 0;
    }
    fiber_yield(s, f);
    return 0;
  }
  case SZ_IO_HANDLE_ERROR: {
    SzIo *inner = io_child(cur, &cur->as.handle_error.inner);
    f->stack = cont_push_handle(f->stack, cur->as.handle_error.handler,
                                io_slot_child(cur, &cur->as.handle_error.env));
    fiber_set_cur(f, inner);
    if (!f->cur) {
      fiber_finish(s, f, 0, NULL,
                   sz_error_new(5, "handleErrorWith inner is null"));
      return 0;
    }
    fiber_yield(s, f);
    return 0;
  }
  case SZ_IO_ATTEMPT: {
    SzIo *inner = io_child(cur, &cur->as.attempt_inner);
    SzIo *mapped = fm_drop(inner, attempt_ok, NULL);
    SzIo *handled = sz_io_handle_error_with(mapped, attempt_err, NULL);
    sz_release(mapped);
    fiber_set_cur(f, handled);
    fiber_yield(s, f);
    return 0;
  }
  case SZ_IO_RACE: {
    Fiber *left = fiber_new(io_child(cur, &cur->as.race.left), f, JOIN_RACE, 0);
    Fiber *right = fiber_new(io_child(cur, &cur->as.race.right), f, JOIN_RACE, 1);
    f->children[0] = left;
    f->children[1] = right;
    f->children_settled = 0;
    f->join_kind = JOIN_RACE;
    f->state = FIB_JOIN;
    fiber_set_cur(f, NULL);
    ready_enqueue(s, left);
    ready_enqueue(s, right);
    return 0;
  }
  case SZ_IO_BOTH: {
    Fiber *left = fiber_new(io_child(cur, &cur->as.both.left), f, JOIN_BOTH, 0);
    Fiber *right = fiber_new(io_child(cur, &cur->as.both.right), f, JOIN_BOTH, 1);
    f->children[0] = left;
    f->children[1] = right;
    f->children_settled = 0;
    f->join_kind = JOIN_BOTH;
    f->state = FIB_JOIN;
    fiber_set_cur(f, NULL);
    ready_enqueue(s, left);
    ready_enqueue(s, right);
    return 0;
  }
  case SZ_IO_ENSURE: {
    SzIo *fin = io_child(cur, &cur->as.ensure.finalizer);
    SzIo *inner = io_child(cur, &cur->as.ensure.inner);
    f->stack = cont_push_ensure(f->stack, fin);
    fiber_set_cur(f, inner);
    fiber_yield(s, f);
    return 0;
  }
  case SZ_IO_TIMEOUT: {
    SzIo *body_io = io_child(cur, &cur->as.timeout.inner);
    Fiber *timer = fiber_new(sz_io_sleep_ms(cur->as.timeout.ms), f, JOIN_TIMEOUT, 0);
    Fiber *body = fiber_new(body_io, f, JOIN_TIMEOUT, 1);
    f->children[0] = timer;
    f->children[1] = body;
    f->children_settled = 0;
    f->join_kind = JOIN_TIMEOUT;
    f->state = FIB_JOIN;
    fiber_set_cur(f, NULL);
    ready_enqueue(s, timer);
    ready_enqueue(s, body);
    return 0;
  }
  case SZ_IO_FOREVER: {
    SzIo *inner = cur->as.loop.inner;
    sz_retain(inner);
    f->stack = cont_push_loop(f->stack, LOOP_FOREVER, inner, 0);
    cur->as.loop.inner = NULL;
    fiber_set_cur(f, inner);
    if (!f->cur) {
      fiber_finish(s, f, 0, NULL, sz_error_new(5, "forever inner is null"));
      return 0;
    }
    fiber_yield(s, f);
    return 0;
  }
  case SZ_IO_REPEAT_N: {
    SzIo *inner = cur->as.loop.inner;
    sz_retain(inner);
    f->stack =
        cont_push_loop(f->stack, LOOP_REPEAT, inner, cur->as.loop.n);
    cur->as.loop.inner = NULL;
    fiber_set_cur(f, inner);
    if (!f->cur) {
      fiber_finish(s, f, 0, NULL, sz_error_new(5, "repeatN inner is null"));
      return 0;
    }
    fiber_yield(s, f);
    return 0;
  }
  case SZ_IO_RETRY_N: {
    SzIo *inner = cur->as.loop.inner;
    sz_retain(inner);
    f->stack =
        cont_push_loop(f->stack, LOOP_RETRY, inner, cur->as.loop.n);
    cur->as.loop.inner = NULL;
    fiber_set_cur(f, inner);
    if (!f->cur) {
      fiber_finish(s, f, 0, NULL, sz_error_new(5, "retryN inner is null"));
      return 0;
    }
    fiber_yield(s, f);
    return 0;
  }
  case SZ_IO_FORK: {
    SzIo *inner = io_child(cur, &cur->as.fork_inner);
    Fiber *child = fiber_new(inner, f, JOIN_NONE, 0);
    child->forked = 1;
    forked_live_add(s, child);
    ready_enqueue(s, child);
    fiber_set_cur(f, pure_drop((void *)child));
    ready_enqueue(s, f);
    return 0;
  }
  case SZ_IO_JOIN: {
    Fiber *target = (Fiber *)cur->as.fiber;
    if (!target) {
      fiber_fail(s, f, sz_error_new(1, "null fiber"));
      return 0;
    }
    if (target->state == FIB_DONE) {
      if (target->result_ok) {
        fiber_set_pure_retained(f, target->result_value);
        ready_enqueue(s, f);
      } else {
        fiber_fail(s, f, error_copy_or_interrupt(target->result_error));
      }
      return 0;
    }
    if (target->state == FIB_CANCELLED) {
      fiber_fail(s, f, error_copy_or_interrupt(target->result_error));
      return 0;
    }
    f->state = FIB_FWAIT;
    f->fwait = target;
    f->fwait_join = 1;
    fiber_set_cur(f, NULL);
    fiber_join_waiter_add(target, f);
    return 0;
  }
  case SZ_IO_INTERRUPT: {
    Fiber *target = (Fiber *)cur->as.fiber;
    if (!target) {
      fiber_fail(s, f, sz_error_new(1, "null fiber"));
      return 0;
    }
    if (target->state == FIB_DONE || target->state == FIB_CANCELLED) {
      fiber_set_cur(f, pure_drop(NULL));
      ready_enqueue(s, f);
      return 0;
    }
    fiber_cancel(s, target);
    if (target->state == FIB_DONE || target->state == FIB_CANCELLED) {
      fiber_set_cur(f, pure_drop(NULL));
      ready_enqueue(s, f);
      return 0;
    }
    f->state = FIB_FWAIT;
    f->fwait = target;
    f->fwait_join = 0;
    fiber_set_cur(f, NULL);
    fiber_join_waiter_add(target, f);
    return 0;
  }
  case SZ_IO_QUEUE_TAKE: {
    /* Share rule of io_child: a loop re-steps this node, so retain the
     * handle and keep the slot when the node is shared. */
    SzQueue *q = (SzQueue *)io_slot_child(cur, (void **)&cur->as.queue_take);
    if (!q) {
      fiber_finish(s, f, 0, NULL, sz_error_new(1, "null queue"));
      return 0;
    }
    sz_effect_log("queue.take");
    if (sz_testrt_fault_tick(SZ_FAULT_QUEUE)) {
      sz_release(q);
      fiber_fail(s, f, sz_error_new(8, "Queue.take: injected fault"));
      return 0;
    }
    if (q->len > 0) {
      void *v = q->items[q->head];
      q->items[q->head] = NULL;
      q->head++;
      if (q->head == q->cap)
        q->head = 0;
      q->len--;
      /* Transfer the offer retain. Keep qwait until take completes. */
      f->qwait = q;
      fiber_set_cur(f, pure_drop(v));
      ready_enqueue(s, f);
      return 0;
    }
    f->state = FIB_QWAIT;
    f->qwait = q;
    fiber_set_cur(f, NULL);
    queue_waiter_add(q, f);
    return 0;
  }
  case SZ_IO_DEFERRED_GET: {
    SzDeferred *d =
        (SzDeferred *)io_slot_child(cur, (void **)&cur->as.deferred_get);
    if (!d) {
      fiber_finish(s, f, 0, NULL, sz_error_new(1, "null deferred"));
      return 0;
    }
    if (d->completed) {
      if (!d->ok) {
        fiber_fail(s, f, deferred_copy_error(d));
        sz_release(d);
        return 0;
      }
      fiber_set_pure_retained(f, d->value);
      sz_release(d);
      ready_enqueue(s, f);
      return 0;
    }
    f->state = FIB_DWAIT;
    f->dwait = d;
    fiber_set_cur(f, NULL);
    def_waiter_add(d, f);
    return 0;
  }
  case SZ_IO_POLL_FD: {
    struct pollfd pfd;
    int n;
    pfd.fd = cur->as.poll.fd;
    pfd.events = (short)cur->as.poll.events;
    pfd.revents = 0;
    n = poll(&pfd, 1, 0);
    if (n < 0 && errno != EINTR) {
      fiber_fail(s, f, sz_error_new(6, "poll failed"));
      return 0;
    }
    if (n > 0 && (pfd.revents & POLLNVAL)) {
      fiber_fail(s, f, sz_error_new(6, "poll failed"));
      return 0;
    }
    if (n > 0) {
      fiber_set_cur(f, pure_drop(NULL));
      ready_enqueue(s, f);
      return 0;
    }
    f->poll_fd = cur->as.poll.fd;
    f->poll_events = cur->as.poll.events;
    f->state = FIB_POLL;
    fiber_set_cur(f, NULL);
    poller_add(s, f);
    return 0;
  }
  default:
    fiber_finish(s, f, 0, NULL, sz_error_new(4, "invalid IO tag"));
    return 0;
  }
}

static int wake_sleepers(Sched *s, int64_t now) {
  Fiber *f = s->sleepers;
  Fiber *next;
  int woke = 0;
  s->sleepers = NULL;
  while (f) {
    next = f->wait_next;
    f->wait_next = NULL;
    if (f->state == FIB_CANCELLED) {
      f = next;
      continue;
    }
    if (f->state == FIB_SLEEP && f->wake_at <= now) {
      fiber_set_cur(f, pure_drop(NULL));
      ready_enqueue(s, f);
      woke = 1;
    } else if (f->state == FIB_SLEEP) {
      f->wait_next = s->sleepers;
      s->sleepers = f;
    }
    f = next;
  }
  return woke;
}

static int64_t next_wake_at(Sched *s) {
  Fiber *f = s->sleepers;
  int64_t best = -1;
  while (f) {
    if (f->state == FIB_SLEEP && (best < 0 || f->wake_at < best))
      best = f->wake_at;
    f = f->wait_next;
  }
  return best;
}

enum { SZ_POLL_CAP = 64 };

static int fill_pollfds(Sched *s, struct pollfd *pfds, Fiber **fibs, int cap) {
  Fiber *f = s->pollers;
  int n = 0;
  while (f && n < cap) {
    pfds[n].fd = f->poll_fd;
    pfds[n].events = (short)(f->poll_events ? f->poll_events : POLLIN);
    pfds[n].revents = 0;
    fibs[n] = f;
    n++;
    f = f->wait_next;
  }
  return n;
}

static int wake_pollers(Sched *s, struct pollfd *pfds, Fiber **fibs, int n) {
  int i;
  int woke = 0;
  for (i = 0; i < n; i++) {
    Fiber *f = fibs[i];
    short rev;
    if (!f || f->state != FIB_POLL)
      continue;
    rev = pfds[i].revents;
    if (!rev)
      continue;
    poller_remove(s, f);
    if (rev & POLLNVAL) {
      fiber_fail(s, f, sz_error_new(6, "poll failed"));
    } else {
      fiber_set_cur(f, pure_drop(NULL));
      ready_enqueue(s, f);
    }
    woke = 1;
  }
  return woke;
}

static int idle_advance(Sched *s) {
  for (;;) {
    int64_t now = sz_clock_monotonic_ms_sync();
    int64_t next = next_wake_at(s);
    int64_t delta;
    struct pollfd pfds[SZ_POLL_CAP];
    Fiber *fibs[SZ_POLL_CAP];
    int npoll;
    int timeout_ms;
    int pr;
    if (s->signal_owner && !s->interrupted &&
        atomic_load_explicit(&g_runtime_signal, memory_order_relaxed))
      return 1;
    if (next >= 0 && next <= now)
      return wake_sleepers(s, now);
    npoll = fill_pollfds(s, pfds, fibs, SZ_POLL_CAP);
    if (npoll <= 0 && next < 0)
      return 0;
    if (npoll <= 0) {
      delta = next - now;
      if (sz_testrt_clock_is_fake()) {
        sz_testrt_clock_advance(delta);
        now = sz_clock_monotonic_ms_sync();
        return wake_sleepers(s, now);
      }
      {
        struct timespec ts;
        struct timespec rem;
        if (s->signal_owner && !s->interrupted && delta > 50)
          delta = 50;
        ts.tv_sec = (time_t)(delta / 1000);
        ts.tv_nsec = (long)((delta % 1000) * 1000000L);
        if (nanosleep(&ts, &rem) < 0 && errno == EINTR)
          continue;
      }
      now = sz_clock_monotonic_ms_sync();
      if (wake_sleepers(s, now))
        return 1;
      continue;
    }
    if (sz_testrt_clock_is_fake() && !sz_net_live_replay()) {
      /* Simulated pollers: do not wait on the wall. Virtual time does not
       * move until a sleeper wins. */
      pr = poll(pfds, (nfds_t)npoll, 0);
      if (pr < 0 && errno == EINTR)
        continue;
      now = sz_clock_monotonic_ms_sync();
      if (pr > 0 && wake_pollers(s, pfds, fibs, npoll))
        return 1;
      if (wake_sleepers(s, now))
        return 1;
      if (pr < 0)
        return 0;
      if (next < 0)
        return 0;
      delta = next - now;
      if (delta > 0)
        sz_testrt_clock_advance(delta);
      now = sz_clock_monotonic_ms_sync();
      return wake_sleepers(s, now);
    }
    /* Live sockets: wait on the kernel. A virtual skip fires connect
     * timeouts before loopback TCP finishes. Live replay advances the
     * fake clock by the wall wait so deadlines stay in virtual ms. */
    if (next < 0)
      timeout_ms = -1;
    else {
      delta = next - now;
      if (delta < 0)
        delta = 0;
      if (delta > 86400000)
        delta = 86400000;
      timeout_ms = (int)delta;
    }
    if (s->signal_owner && !s->interrupted &&
        (timeout_ms < 0 || timeout_ms > 50))
      timeout_ms = 50;
    {
      struct timespec w0;
      struct timespec w1;
      int fake = sz_testrt_clock_is_fake();
      if (fake)
        clock_gettime(CLOCK_MONOTONIC, &w0);
      pr = poll(pfds, (nfds_t)npoll, timeout_ms);
      if (pr < 0 && errno == EINTR)
        continue;
      if (fake) {
        int64_t waited;
        clock_gettime(CLOCK_MONOTONIC, &w1);
        waited = (int64_t)(w1.tv_sec - w0.tv_sec) * 1000 +
                 (int64_t)(w1.tv_nsec - w0.tv_nsec) / 1000000;
        if (waited > 0)
          sz_testrt_clock_advance(waited);
      }
    }
    now = sz_clock_monotonic_ms_sync();
    if (pr > 0 && wake_pollers(s, pfds, fibs, npoll))
      return 1;
    if (wake_sleepers(s, now))
      return 1;
    if (pr < 0)
      return 0;
  }
}

static void cancel_forked_orphans(Sched *s) {
  Fiber *f = s->forked_live;
  while (f) {
    Fiber *next = f->forked_next;
    if (f->state != FIB_DONE && f->state != FIB_CANCELLED)
      fiber_cancel(s, f);
    f = next;
  }
}

static void fiber_release_result(Fiber *f) {
  void *v = f->result_value;
  SzError *err = f->result_error;
  f->result_value = NULL;
  f->result_error = NULL;
  sz_release(v);
  sz_error_free(err);
}

static void sched_free_fibers(Sched *s) {
  Fiber *f = s->all_fibers;
  s->all_fibers = NULL;
  s->root = NULL;
  while (f) {
    Fiber *n = f->all_next;
    sz_release(f->cur);
    f->cur = NULL;
    if (f->qwait) {
      sz_release(f->qwait);
      f->qwait = NULL;
    }
    if (f->dwait) {
      def_waiter_remove(f->dwait, f);
      sz_release(f->dwait);
      f->dwait = NULL;
    }
    cont_free_all(f->stack);
    f->stack = NULL;
    fiber_release_result(f);
    sz_free(f);
    f = n;
  }
}

void sz_fiber_census(int64_t *live, int64_t *ready, int64_t *parked,
                     int64_t *done) {
  int64_t l = 0;
  int64_t r = 0;
  int64_t p = 0;
  int64_t d = 0;
  Fiber *f;
  if (g_sched) {
    for (f = g_sched->all_fibers; f; f = f->all_next) {
      l += 1;
      if (f->state == FIB_READY)
        r += 1;
      else if (f->state == FIB_DONE || f->state == FIB_CANCELLED)
        d += 1;
      else
        p += 1;
    }
  }
  if (live)
    *live = l;
  if (ready)
    *ready = r;
  if (parked)
    *parked = p;
  if (done)
    *done = d;
}

void *sz_sched_detach(void) {
  Sched *s = g_sched;
  g_sched = NULL;
  return s;
}

void sz_sched_attach(void *sched) { g_sched = (Sched *)sched; }

static SzIoResult run_io(SzIo *root) {
  Sched *previous_sched = g_sched;
  Sched sched;
  SzIoResult result;
  uint64_t steps = 0;
  int bounded = sz_testrt_clock_is_fake();
  result.ok = 0;
  result.value = NULL;
  result.error = NULL;

  if (!root) {
    result.error = sz_error_new(1, "null IO");
    return result;
  }

  memset(&sched, 0, sizeof(sched));
  snprintf(sched.pick_name, sizeof sched.pick_name, "%s", g_pick_run_name);
  sched.bounded = bounded;
  sched_arm_from_env(&sched);
  g_sched = &sched;
  sched.bounded = bounded;
  sched.signal_owner = !previous_sched && !bounded && g_runtime_signals_armed;
  sched.root = fiber_new(root, NULL, JOIN_NONE, 0);
  ready_enqueue(&sched, sched.root);

  {
    int deadlocked = 0;
    for (;;) {
      Fiber *f;
      if (sched.signal_owner && !sched.interrupted) {
        int sig = atomic_load_explicit(&g_runtime_signal, memory_order_relaxed);
        if (sig) {
          sched.interrupted = sig;
          fiber_cancel(&sched, sched.root);
        }
      }
      f = ready_dequeue(&sched);
      if (sched.drift_step)
        break;
      if (f) {
        if (f->state == FIB_CANCELLED || f->state == FIB_DONE)
          continue;
        /* Zero-delay loops cannot advance the simulation clock. */
        if (bounded && ++steps > 1000000)
          sz_panic("simulation exceeds 1000000 scheduler steps");
        sched.current = f;
        step_fiber(&sched, f);
        sched.previous = f->state == FIB_READY ? f : NULL;
        sched.current = NULL;
        /* Drain ready (including cancel finalizers) before exiting on root done. */
        continue;
      }
      if (sched.root->state == FIB_DONE || sched.root->state == FIB_CANCELLED) {
        if (!sz_testrt_skip_orphan_cancel())
          cancel_forked_orphans(&sched);
        if (sched.ready_head)
          continue;
        break;
      }
      if (idle_advance(&sched))
        continue;
      /* Deadlock: no ready fibers and nothing to wake. Cancel the root once
       * and keep draining so its IO.ensure finalizers still run. */
      if (!deadlocked) {
        deadlocked = 1;
        fiber_cancel(&sched, sched.root);
        continue;
      }
      break;
    }
  }

  {
    int root_settled = sched.root->state == FIB_DONE ||
                       sched.root->state == FIB_CANCELLED;
  if (sched.interrupted) {
    result.error = sz_error_new(1, "interrupted");
  } else if (sched.drift_step) {
    char msg[128];
    snprintf(msg, sizeof msg,
             "schedule drift: recorded fiber %d not ready at contention "
             "step %d",
             (int)sched.drift_want, sched.drift_step);
    result.ok = 0;
    result.error = sz_error_new(1, msg);
  } else if (sched.root->state == FIB_DONE && sched.root->result_ok &&
             (sched.replay_n > sched.pct_contention ||
              (sched.replay_fibers &&
               (sched.replay_n != sched.pct_contention ||
                sched.replay_fibers != g_fiber_ordinal)))) {
    result.ok = 0;
    result.error = sz_error_new(
        1, "schedule drift: recorded picks or fiber count differ");
  } else if (sched.root->state == FIB_DONE && sched.root->result_ok) {
    result.ok = 1;
    result.value = sched.root->result_value;
    sched.root->result_value = NULL;
  } else if (sched.root->state == FIB_DONE) {
      result.ok = 0;
      result.error = sched.root->result_error;
      sched.root->result_error = NULL;
      if (!result.error)
        result.error = sz_error_new(1, "IO failed");
    } else {
      fiber_cancel(&sched, sched.root);
      result.ok = 0;
      result.error =
          sz_error_new(8, "deadlock: all fibers parked with no timer pending");
    }
    if (sz_testrt_oracles_armed() && root_settled) {
      Fiber *f;
      for (f = sched.all_fibers; f; f = f->all_next) {
        if (f->state != FIB_DONE && f->state != FIB_CANCELLED) {
          fprintf(stderr,
                  "scuzz: leftover park: fiber still parked at quiescence\n");
          sz_panic("leftover park: fiber still parked at quiescence");
        }
      }
    }
  }

  g_sched = previous_sched;
  sched_pick_log_flush(&sched);
  sched_choices(&sched, 1, steps, result.ok);
  sched_free_fibers(&sched);
  free(sched.pick_log);
  free(sched.replay);
  return result;
}

SzIoResult sz_io_unsafe_run(SzIo *root) { return run_io(root); }

/* UI callbacks (taps, Signal.map over IO) have no error channel. An unhandled
   failure mirrors main: report and die so fuzz/tests observe it. */
void *sz_io_unsafe_run_or_die(SzIo *root) {
  sz_retain(root);
  SzIoResult r = run_io(root);
  if (!r.ok) {
    sz_property_reject_error(r.error);
    fprintf(stderr, "scuzz: IO failed in UI callback: %s\n",
            r.error ? sz_string_cstr(r.error->message) : "unknown");
    fflush(stderr);
    if (r.error)
      sz_error_free(r.error);
    exit(1);
  }
  return r.value;
}

static SzIo *ui_callback_error(SzError *error, void *env) {
  (void)env;
  sz_property_reject_error(error);
  fprintf(stderr, "scuzz: IO failed in UI callback: %s\n",
          error ? sz_string_cstr(error->message) : "unknown");
  fflush(stderr);
  exit(1);
}

void sz_io_submit_ui(SzIo *io) {
  if (io && io->tag == SZ_IO_PURE) {
    /* A pure tap handler has no IO tail. Compiled handlers submit only when
     * the closure returns IO; the evaluator host submits its unwrapped Value.
     * Skipping a pure submission keeps the fiber census identical. */
    sz_release(io);
    return;
  }
  if (!g_sched || !g_sched->current) {
    sz_release(sz_io_unsafe_run_or_die(io));
    return;
  }
  SzIo *handled = sz_io_handle_error_with(io, ui_callback_error, NULL);
  Fiber *child = fiber_new(handled, g_sched->current, JOIN_NONE, 0);
  child->ui_callback = 2;
  child->forked = 1;
  forked_live_add(g_sched, child);
  ready_enqueue(g_sched, child);
}

int sz_io_ui_pending(void) {
  if (!g_sched) return 0;
  for (Fiber *f = g_sched->all_fibers; f; f = f->all_next)
    if (f->ui_callback && f->state != FIB_DONE && f->state != FIB_CANCELLED)
      return 1;
  return 0;
}

void sz_io_ui_cancel(void) {
  if (!g_sched) return;
  for (Fiber *f = g_sched->all_fibers; f; f = f->all_next)
    if (f->ui_callback) fiber_cancel(g_sched, f);
}

static int ui_reapable(Fiber *f) {
  return f && f->ui_callback && (!f->forked || f->ui_callback == 2) &&
         (f->state == FIB_DONE || f->state == FIB_CANCELLED);
}

void sz_io_ui_reap(void) {
  if (!g_sched || sz_io_ui_pending()) return;
  /* Explicit fork handles stay valid. UI handlers have no exposed handle. */
  for (Fiber *f = g_sched->all_fibers; f; f = f->all_next)
    if (!ui_reapable(f) && ui_reapable(f->parent)) f->parent = NULL;
  Fiber **slot = &g_sched->all_fibers;
  while (*slot) {
    Fiber *f = *slot;
    if (!ui_reapable(f)) { slot = &f->all_next; continue; }
    *slot = f->all_next;
    sz_release(f->cur);
    cont_free_all(f->stack);
    fiber_release_result(f);
    sz_free(f);
  }
}

typedef struct {
  SzIo *program;
  int argc;
  char **argv;
  int rc;
  int block_signals;
} SzMainArgs;

#if defined(__APPLE__)
/* Worker finished - main thread may leave the CFRunLoop park. */
static volatile int g_sz_main_worker_done;
static int g_sz_main_rc;

/* AppKit can stay inside a window or exit call after the worker is done.
 * Leave the process so a closed session does not stay up. */
static void sz_main_force_exit(void *ctx) {
  (void)ctx;
  fflush(NULL);
  _exit(g_sz_main_rc);
}

static void sz_main_arm_exit(void) {
  dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, (int64_t)NSEC_PER_SEC),
                   dispatch_get_global_queue(0, 0), NULL, sz_main_force_exit);
}
#endif

#if defined(__APPLE__)
static void sz_block_interrupt_signals(void);
#endif

static void *sz_runtime_main_worker(void *arg) {
  SzMainArgs *a = (SzMainArgs *)arg;
#if defined(__APPLE__)
  if (a->block_signals)
    sz_block_interrupt_signals();
#endif
  if (a->argc > 0 && a->argv)
    sz_sys_set_args(a->argc, a->argv);
  {
    /* Judge mode: registered relation claims judge a pair of v1 timeline
     * dumps; main does not run. */
    const char *jr = getenv("SCUZZ_JUDGE_REL");
    if (jr && jr[0]) {
      a->rc = sz_judge_rel_main(jr);
      goto done;
    }
  }
  {
    const char *tr = getenv("SCUZZ_TESTRT");
    if (tr && tr[0] == '1') {
      sz_testrt_install();
      /* A probe is a child of scuzz fuzz; exit 134 skips the host core
       * handler on a panic. */
      sz_panic_exit();
    }
  }
  {
    sz_testrt_fault_hold();
    sz_sched_picks_probe_reset();
    sz_scenario_run_setup();
    sz_testrt_fault_release();
  }
  {
    /* Drive-script mode: registered oracles run; @main does not.
     * Fuzz probes of a large @main (cli-ok) must not double-release. */
    const char *ds = getenv("SCUZZ_DRIVE_SCRIPT");
    if (ds && ds[0]) {
      sz_driver_run_script(ds);
      sz_property_session_end();
      a->rc = 0;
    } else {
      SzIoResult r;
      sz_sched_set_pick_name("main");
      r = sz_io_unsafe_run(a->program);
      if (!r.ok) {
        sz_property_reject_error(r.error);
        fprintf(stderr, "scuzz: IO failed: %s\n",
                r.error ? sz_string_cstr(r.error->message) : "unknown");
        if (r.error)
          sz_error_free(r.error);
        a->rc = 1;
      } else {
        sz_property_session_end();
        a->rc = 0;
      }
    }
  }
  sz_property_sometimes_flush();
  sz_timeline_varied_flush();
  sz_property_classify_flush();
  sz_timeline_claim_flush();
#ifdef SZ_ASAN
  {
    const char *tr = getenv("SCUZZ_TESTRT");
    if (tr && tr[0] == '1') {
      sz_testrt_reset();
      sz_alloc_sweep();
    }
  }
#endif
done:
  {
    int sig = atomic_load_explicit(&g_runtime_signal, memory_order_relaxed);
    if (sig)
      a->rc = 128 + sig;
  }
#if defined(__APPLE__)
  g_sz_main_rc = a->rc;
  g_sz_main_worker_done = 1;
  /* Wake the main CFRunLoop so it notices the done flag promptly. */
  CFRunLoopStop(CFRunLoopGetMain());
  sz_main_arm_exit();
#endif
  return NULL;
}

#ifndef __EMSCRIPTEN__
/* The scheduler cancels its root and drains finalizers after an interrupt. */
static void sz_interrupt_signal(int sig) {
  int expected = 0;
  atomic_compare_exchange_strong_explicit(&g_runtime_signal, &expected, sig,
                                         memory_order_relaxed,
                                         memory_order_relaxed);
}

#if defined(__APPLE__)
/* CFRunLoop owns the main thread. A waiter records blocked signals. */
static sigset_t g_sz_interrupt_set;

static void *sz_interrupt_waiter(void *arg) {
  (void)arg;
  pthread_sigmask(SIG_BLOCK, &g_sz_interrupt_set, NULL);
  for (;;) {
    int sig = 0;
    if (sigwait(&g_sz_interrupt_set, &sig) == 0)
      sz_interrupt_signal(sig);
  }
  return NULL;
}
#endif

static void sz_arm_interrupt_signals(void) {
  struct sigaction sa;
  const char *tr = getenv("SCUZZ_TESTRT");
#if defined(__APPLE__)
  pthread_t waiter;
#endif
  atomic_store_explicit(&g_runtime_signal, 0, memory_order_relaxed);
  if (tr && tr[0] == '1') {
    g_runtime_signals_armed = 0;
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    return;
  }
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = sz_interrupt_signal;
  sigemptyset(&sa.sa_mask);
#if defined(__APPLE__)
  sigemptyset(&g_sz_interrupt_set);
  sigaddset(&g_sz_interrupt_set, SIGINT);
  sigaddset(&g_sz_interrupt_set, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &g_sz_interrupt_set, NULL);
#endif
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  g_runtime_signals_armed = 1;
#if defined(__APPLE__)
  if (pthread_create(&waiter, NULL, sz_interrupt_waiter, NULL) == 0)
    pthread_detach(waiter);
#endif
}

#if defined(__APPLE__)
/* Put the mask and the handler back. A library can replace them. */
static void sz_reassert_interrupt_signals(void) {
  struct sigaction sa;
  if (!g_runtime_signals_armed)
    return;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = sz_interrupt_signal;
  sigemptyset(&sa.sa_mask);
  pthread_sigmask(SIG_BLOCK, &g_sz_interrupt_set, NULL);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
}

static void sz_interrupt_check_pending(void) {
  sigset_t pending;
  if (!g_runtime_signals_armed || sigpending(&pending) != 0)
    return;
  if (sigismember(&pending, SIGINT))
    sz_interrupt_signal(SIGINT);
  if (sigismember(&pending, SIGTERM))
    sz_interrupt_signal(SIGTERM);
}

static void sz_block_interrupt_signals(void) {
  if (g_runtime_signals_armed)
    pthread_sigmask(SIG_BLOCK, &g_sz_interrupt_set, NULL);
}
#endif
#endif

void sz_exec_child_signals(void) {
#ifndef __EMSCRIPTEN__
  sigset_t set;
  if (!g_runtime_signals_armed)
    return;
  /* Drop a signal that arrived before exec. Then use the default action
   * and unblock, so the new program still stops on SIGINT and SIGTERM. */
  signal(SIGINT, SIG_IGN);
  signal(SIGTERM, SIG_IGN);
  signal(SIGINT, SIG_DFL);
  signal(SIGTERM, SIG_DFL);
  sigemptyset(&set);
  sigaddset(&set, SIGINT);
  sigaddset(&set, SIGTERM);
  pthread_sigmask(SIG_UNBLOCK, &set, NULL);
#endif
}

int sz_runtime_main_args(SzIo *program, int argc, char **argv) {
  /* Run the program on a heap-allocated stack so generated IR (deep but
   * bounded) does not depend on the process main-thread ulimit. Required on
   * macOS. `ulimit -s` cannot grow the main stack. */
  SzMainArgs args;
#ifndef __EMSCRIPTEN__
  pthread_t thr;
  pthread_attr_t attr;
  size_t stack = 64u * 1024u * 1024u;
  int perr;
#endif

  args.program = program;
  args.argc = argc;
  args.argv = argv;
  args.rc = 1;
  args.block_signals = 0;

#ifdef __EMSCRIPTEN__
  sz_runtime_main_worker(&args);
  return args.rc;
#else
  sz_arm_interrupt_signals();
  perr = pthread_attr_init(&attr);
  if (perr != 0)
    sz_panic("pthread_attr_init failed");
  perr = pthread_attr_setstacksize(&attr, stack);
  if (perr != 0) {
    pthread_attr_destroy(&attr);
    /* Fall back to the calling thread if the platform rejects the size. */
    sz_runtime_main_worker(&args);
    return args.rc;
  }
#if defined(__APPLE__)
  g_sz_main_worker_done = 0;
  args.block_signals = 1;
#endif
  perr = pthread_create(&thr, &attr, sz_runtime_main_worker, &args);
  pthread_attr_destroy(&attr);
  if (perr != 0) {
    args.block_signals = 0;
    sz_runtime_main_worker(&args);
    return args.rc;
  }
#if defined(__APPLE__)
  /* Keep the process main thread in the CFRunLoop so AppKit work (NSWindow)
   * dispatched from the worker can run. A plain pthread_join deadlocks
   * with dispatch_sync to the main queue. */
  while (!g_sz_main_worker_done) {
    sz_reassert_interrupt_signals();
    sz_interrupt_check_pending();
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
  }
#endif
  perr = pthread_join(thr, NULL);
  if (perr != 0)
    sz_panic("pthread_join failed");
  return args.rc;
#endif
}
