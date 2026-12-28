#define _GNU_SOURCE
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif
#include <openssl/hmac.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include "scuzz_rt.h"
#include "../src/net_transport.h"
#include "../src/rt_util.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

static SzList *json_test_path(const char *left, const char *right) {
  SzString *a = sz_string_from_cstr(left);
  SzString *b = sz_string_from_cstr(right);
  SzList *path = sz_list_cons(a, sz_list_cons(b, sz_list_nil()));
  sz_release(a);
  sz_release(b);
  return path;
}

static void json_path_expect(const char *text, int ok, const char *err, int null_leaf,
                             int64_t n) {
  SzString *input = sz_string_from_cstr(text);
  SzAdt *parsed = sz_json_parse(input);
  SzList *path = json_test_path("order", "quantity");
  SzAdt *result;
  assert(sz_adt_tag(parsed) == 1);
  result = sz_json_path((SzAdt *)sz_adt_payload(parsed), path);
  sz_release(path);
  sz_release(parsed);
  sz_release(input);
  assert(sz_adt_tag(result) == ok);
  if (ok) {
    SzAdt *value = (SzAdt *)sz_adt_payload(result);
    if (null_leaf)
      assert(sz_json_is_null(value));
    else {
      assert(sz_json_is_int(value));
      assert(sz_unbox_i64(sz_adt_payload(value)) == n);
    }
  } else
    assert(strcmp(sz_string_cstr((SzString *)sz_adt_payload(result)), err) == 0);
  sz_release(result);
}

static SzIo *repeat_n_drop(int64_t n, SzIo *inner);
static SzIo *both_drop(SzIo *left, SzIo *right);

static void complete_deferred(SzDeferred *d, int mode, const char *text) {
  void *value = mode < 2 ? (void *)sz_string_from_cstr(text)
                         : (void *)sz_error_new(7, text);
  SzIo *io = NULL;
  switch (mode) {
  case 0:
    sz_deferred_complete_now(d, value);
    break;
  case 1:
    io = sz_deferred_complete(d, value);
    break;
  case 2:
    sz_deferred_fail_now(d, value);
    break;
  case 3:
    io = sz_deferred_fail(d, value);
    break;
  }
  sz_release(value);
  if (io) {
    SzIoResult result = sz_io_unsafe_run(io);
    assert(result.ok);
  }
}

static void test_deferred_completion(void) {
  size_t base_bytes, base_count, live_bytes, live_count;
  sz_alloc_stats(&base_bytes, &base_count);
  /* The first completion wins across immediate and IO operations.
   * Repeated reads retain the result. Each cell releases its payload. */
  for (int first = 0; first < 4; first++) {
    for (int later = 0; later < 4; later++) {
      SzDeferred *d = sz_deferred_make();
      complete_deferred(d, first, "first");
      complete_deferred(d, later, "later");
      for (int read = 0; read < 2; read++) {
        SzIo *io = sz_deferred_get(d);
        SzIoResult result = sz_io_unsafe_run(io);
        assert(result.ok == (first < 2));
        if (result.ok) {
          assert(!strcmp(sz_string_cstr(result.value), "first"));
          sz_release(result.value);
        } else {
          assert(result.error && result.error->code == 7);
          assert(!strcmp(sz_string_cstr(result.error->message), "first"));
          sz_release(result.error);
        }
      }
      sz_release(d);
      sz_alloc_stats(&live_bytes, &live_count);
      assert(live_bytes == base_bytes && live_count == base_count);
    }
  }
}

static void *nested_pick_name(void *env) {
  char name[] = "inner";
  SzIo *io;
  SzIoResult result;
  (void)env;
  sz_sched_set_pick_name(name);
  memset(name, 'x', sizeof name - 1);
  io = sz_io_pure(NULL);
  result = sz_io_unsafe_run(io);
  assert(result.ok);
  return NULL;
}

static void test_pick_names(void) {
  const char *path = "/tmp/scuzz_test_pick_names.txt";
  char name[] = "outer";
  char text[256] = {0};
  SzIo *io;
  SzIoResult result;
  FILE *file;
  setenv("SCUZZ_SCHED_PICKS_DUMP", path, 1);
  sz_sched_picks_probe_reset();
  sz_sched_set_pick_name(name);
  memset(name, 'x', sizeof name - 1);
  io = sz_io_delay(nested_pick_name, NULL);
  result = sz_io_unsafe_run(io);
  assert(result.ok);
  file = fopen(path, "r");
  assert(file);
  assert(fread(text, 1, sizeof text - 1, file) > 0);
  fclose(file);
  assert(strncmp(text, "inner ", 6) == 0);
  assert(strstr(text, "\nouter "));
  unsetenv("SCUZZ_SCHED_PICKS_DUMP");
  sz_sched_picks_probe_reset();
  remove(path);
}

static void *replay_tick(void *env) {
  (void)env;
  return NULL;
}

static void test_long_replay(void) {
  const char *path = "/tmp/scuzz_test_long_replay.txt";
  char *record = NULL;
  char *replayed = NULL;
  size_t cap = 0;
  FILE *file;
  SzIoResult result;
  SzIo *io;
  setenv("SCUZZ_SCHED_SEED", "0", 1);
  setenv("SCUZZ_SCHED_PICKS_DUMP", path, 1);
  sz_testrt_install();
  sz_sched_picks_probe_reset();
  sz_sched_set_pick_name("long");
  io = both_drop(repeat_n_drop(3000, sz_io_delay(replay_tick, NULL)),
                 repeat_n_drop(3000, sz_io_delay(replay_tick, NULL)));
  result = sz_io_unsafe_run(io);
  assert(result.ok);
  sz_release(result.value);
  file = fopen(path, "r");
  assert(file && getline(&record, &cap, file) > 4096);
  fclose(file);
  record[strcspn(record, "\n")] = 0;
  setenv("SCUZZ_SCHED_PICKS", record, 1);
  setenv("SCUZZ_SCHED_SEED", "42", 1);
  sz_sched_picks_probe_reset();
  sz_sched_set_pick_name("long");
  io = both_drop(repeat_n_drop(3000, sz_io_delay(replay_tick, NULL)),
                 repeat_n_drop(3000, sz_io_delay(replay_tick, NULL)));
  result = sz_io_unsafe_run(io);
  assert(result.ok);
  sz_release(result.value);
  file = fopen(path, "r");
  cap = 0;
  assert(file && getline(&replayed, &cap, file) > 4096);
  fclose(file);
  replayed[strcspn(replayed, "\n")] = 0;
  assert(strcmp(record, replayed) == 0);

  /* A complete replay must not accept a missing final choice. */
  char *last = strrchr(record, ',');
  assert(last);
  *last = 0;
  setenv("SCUZZ_SCHED_PICKS", record, 1);
  sz_sched_picks_probe_reset();
  sz_sched_set_pick_name("long");
  io = both_drop(repeat_n_drop(3000, sz_io_delay(replay_tick, NULL)),
                 repeat_n_drop(3000, sz_io_delay(replay_tick, NULL)));
  result = sz_io_unsafe_run(io);
  assert(!result.ok);
  assert(strstr(sz_string_cstr(result.error->message), "schedule drift"));
  sz_error_free(result.error);
  *last = ',';

  /* An unavailable fiber after choice 16 must cause replay drift. */
  last[1] = '9';
  setenv("SCUZZ_SCHED_PICKS", record, 1);
  sz_sched_picks_probe_reset();
  sz_sched_set_pick_name("long");
  io = both_drop(repeat_n_drop(3000, sz_io_delay(replay_tick, NULL)),
                 repeat_n_drop(3000, sz_io_delay(replay_tick, NULL)));
  result = sz_io_unsafe_run(io);
  assert(!result.ok);
  assert(strstr(sz_string_cstr(result.error->message), "schedule drift"));
  sz_error_free(result.error);
  free(record);
  free(replayed);
  unsetenv("SCUZZ_SCHED_SEED");
  unsetenv("SCUZZ_SCHED_PICKS");
  unsetenv("SCUZZ_SCHED_PICKS_DUMP");
  sz_sched_picks_probe_reset();
  sz_testrt_reset();
  remove(path);
}

static void *check_long_request(void *env) {
  const char *value = getenv("SCUZZ_LONG_REQUEST");
  (void)env;
  assert(value && strlen(value) == 7000);
  for (int i = 0; i < 7000; i++)
    assert(value[i] == 'x');
  return NULL;
}

static void test_long_probe_request(void) {
  const char *path = "/tmp/scuzz_test_long_request.txt";
  SzIo *io;
  SzIo *probe;
  SzIoResult result;
  FILE *file = fopen(path, "w");
  assert(file);
  fputs("TESTRT=1\nLONG_REQUEST=", file);
  for (int i = 0; i < 7000; i++)
    fputc('x', file);
  fputc('\n', file);
  fclose(file);
  setenv("SCUZZ_EV_REQUEST", path, 1);
  io = sz_io_delay(check_long_request, NULL);
  probe = sz_fuzz_probe(io);
  result = sz_io_unsafe_run(probe);
  assert(result.ok);
  sz_release(io);
  assert(!getenv("SCUZZ_LONG_REQUEST"));
  unsetenv("SCUZZ_EV_REQUEST");
  remove(path);
}

void sz_testrt_random_reset_live(void); /* random.c; not in the public header */

static void expect_parse(const char *text, int some, int64_t ms) {
  SzString *s = sz_string_from_cstr(text);
  SzAdt *o = (SzAdt *)sz_clock_parse(s);
  assert(o);
  assert(sz_adt_tag(o) == (some ? 1 : 0));
  if (some)
    assert(sz_unbox_i64(sz_adt_payload(o)) == ms);
  sz_release(o);
  sz_release(s);
}

static void expect_round(int64_t ms) {
  SzString *s = sz_clock_iso8601(ms);
  SzAdt *o = (SzAdt *)sz_clock_parse(s);
  assert(sz_adt_tag(o) == 1);
  assert(sz_unbox_i64(sz_adt_payload(o)) == ms);
  sz_release(o);
  sz_release(s);
}

static SzString *test_list_join(SzList *xs, const char *sep) {
  SzString *s = sz_string_from_cstr(sep ? sep : "");
  SzString *out = sz_list_join(xs, s);
  sz_release(s);
  return out;
}

static int map_test_depth(SzMap *m) {
  int l;
  int r;
  if (!m)
    return 0;
  l = map_test_depth(m->left);
  r = map_test_depth(m->right);
  return 1 + (l > r ? l : r);
}

static void *test_point(int64_t x, int64_t y) {
  void *bx = sz_box_i64(x);
  void *by = sz_box_i64(y);
  SzList *tail = sz_list_cons(by, NULL);
  SzList *spine = sz_list_cons(bx, tail);
  void *adt = sz_adt_new(0, spine);
  sz_release(bx);
  sz_release(by);
  sz_release(tail);
  sz_release(spine);
  return adt;
}

static void *test_tup(int64_t n, const char *text) {
  void *box = sz_box_i64(n);
  SzString *s = sz_string_from_cstr(text);
  void *pair = sz_pair_new(box, s);
  sz_release(box);
  sz_release(s);
  return pair;
}

static SzList *test_i1(int64_t a) {
  void *box = sz_box_i64(a);
  SzList *spine = sz_list_cons(box, NULL);
  sz_release(box);
  return spine;
}

static SzList *test_i2(int64_t a, int64_t b) {
  void *bb = sz_box_i64(b);
  void *ba = sz_box_i64(a);
  SzList *tail = sz_list_cons(bb, NULL);
  SzList *spine = sz_list_cons(ba, tail);
  sz_release(ba);
  sz_release(bb);
  sz_release(tail);
  return spine;
}

static void *test_fbox(double d) {
  int64_t bits = 0;
  memcpy(&bits, &d, sizeof(bits));
  return sz_box_float_bits(bits);
}

static void sleep_us(long us) {
  struct timespec ts;
  if (us <= 0)
    return;
  ts.tv_sec = us / 1000000L;
  ts.tv_nsec = (us % 1000000L) * 1000L;
  nanosleep(&ts, NULL);
}

static int pid_is_zombie(pid_t pid) {
#ifdef __linux__
  char path[64];
  char buf[512];
  FILE *f;
  char *rp;
  if (pid <= 0)
    return 0;
  snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
  f = fopen(path, "r");
  if (!f)
    return 0;
  if (!fgets(buf, (int)sizeof buf, f)) {
    fclose(f);
    return 0;
  }
  fclose(f);
  rp = strrchr(buf, ')');
  return rp && rp[1] == ' ' && rp[2] == 'Z';
#else
  (void)pid;
  return 0;
#endif
}

#ifdef __linux__
static int kill_reap_sleep_children(void) {
  DIR *d;
  struct dirent *ent;
  pid_t self = getpid();
  int killed = 0;
  d = opendir("/proc");
  if (!d)
    return 0;
  while ((ent = readdir(d))) {
    pid_t pid;
    char path[64];
    char buf[512];
    char line[256];
    FILE *f;
    char *rp;
    int ppid = 0;
    size_t n;
    size_t i;
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9')
      continue;
    pid = (pid_t)atoi(ent->d_name);
    if (pid <= 0 || pid == self)
      continue;
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    f = fopen(path, "r");
    if (!f)
      continue;
    if (!fgets(buf, (int)sizeof buf, f)) {
      fclose(f);
      continue;
    }
    fclose(f);
    rp = strrchr(buf, ')');
    if (!rp || sscanf(rp + 2, "%*c %d", &ppid) != 1 || ppid != (int)self)
      continue;
    snprintf(path, sizeof path, "/proc/%d/cmdline", (int)pid);
    f = fopen(path, "r");
    if (!f)
      continue;
    n = fread(line, 1, sizeof line - 1, f);
    fclose(f);
    line[n] = '\0';
    for (i = 0; i < n; i++) {
      if (line[i] == '\0')
        line[i] = ' ';
    }
    if (!strstr(line, "sleep"))
      continue;
    (void)kill(pid, SIGKILL);
    {
      int st = 0;
      (void)waitpid(pid, &st, 0);
    }
    killed++;
  }
  closedir(d);
  return killed;
}
#endif

static uint16_t test_rd16(const uint8_t *p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint16_t dns_qtype_of(const uint8_t *buf, ssize_t n) {
  size_t o = 12;
  if (n < 16)
    return 0;
  while (o < (size_t)n) {
    uint8_t len = buf[o];
    if ((len & 0xC0) != 0)
      return 0;
    if (len == 0) {
      if (o + 3 > (size_t)n)
        return 0;
      return test_rd16(buf + o + 1);
    }
    o += 1 + (size_t)len;
  }
  return 0;
}

static void dns_set_qr(uint8_t *buf, uint16_t ancount) {
  buf[2] = (uint8_t)(buf[2] | 0x80);
  buf[3] = 0x80;
  buf[6] = (uint8_t)(ancount >> 8);
  buf[7] = (uint8_t)ancount;
}

static int delay_calls = 0;
static void *delay_inc(void *env) {
  (void)env;
  delay_calls++;
  return (void *)(intptr_t)42;
}

static void *take_hit(void *env) {
  delay_calls++;
  return sz_string_from_cstr((const char *)env);
}

static SzIo *cont_delay_inc(void *value, void *env) {
  (void)env;
  sz_release(value);
  return sz_io_delay(delay_inc, NULL);
}

static SzIo *cont_delay_calls(void *value, void *env) {
  (void)env;
  sz_release(value);
  return sz_io_pure((void *)(intptr_t)delay_calls);
}

static SzIo *handle_delay_calls(SzError *err, void *env) {
  (void)env;
  sz_error_free(err);
  return sz_io_pure((void *)(intptr_t)delay_calls);
}

static SzIo *cont_println(void *value, void *env) {
  (void)value;
  (void)env;
  return sz_io_println_cstr("after-flatmap");
}

static SzIo *cont_pure_unit(void *value, void *env) {
  (void)value;
  (void)env;
  return pure_drop(NULL);
}

static int lang_released = 0;
static void *lang_release_thunk(void *env) {
  (void)env;
  lang_released = 1;
  return NULL;
}
static SzIo *lang_release(void *acquired, void *env) {
  (void)env;
  assert(acquired);
  return sz_io_delay(lang_release_thunk, NULL);
}
static SzIo *lang_release_pure_str(void *acquired, void *env) {
  (void)acquired;
  (void)env;
  return pure_drop(sz_string_from_cstr("x"));
}
static SzLangResource *lang_make_tok(void) {
  SzIo *acq = pure_drop(sz_string_from_cstr("tok"));
  SzLangResource *lr = sz_lang_resource_make(acq, lang_release, NULL);
  sz_release(acq);
  return lr;
}
static SzIo *repeat_n_drop(int64_t n, SzIo *inner) {
  SzIo *io = sz_io_repeat_n(n, inner);
  sz_release(inner);
  return io;
}
static SzIo *retry_n_drop(int64_t n, SzIo *inner) {
  SzIo *io = sz_io_retry_n(n, inner);
  sz_release(inner);
  return io;
}
static SzIo *fork_drop(SzIo *inner) {
  SzIo *io = sz_fiber_fork(inner);
  sz_release(inner);
  return io;
}
static SzIo *timeout_drop(int64_t ms, SzIo *inner) {
  SzIo *io = sz_io_timeout(ms, inner);
  sz_release(inner);
  return io;
}
static SzIo *ensure_drop(SzIo *inner, SzIo *finalizer) {
  SzIo *io = sz_io_ensure(inner, finalizer);
  sz_release(inner);
  sz_release(finalizer);
  return io;
}
static SzIo *both_drop(SzIo *left, SzIo *right) {
  SzIo *io = sz_io_both(left, right);
  sz_release(left);
  sz_release(right);
  return io;
}
static SzIo *recover_value(void *value, void *env) {
  SzIo *io;
  assert(sz_ptr_eq(value, env));
  io = sz_io_pure(value);
  sz_release(value);
  return io;
}

static SzIo *handle_drop(SzIo *inner, SzErrorHandler handler, void *env) {
  SzIo *io = sz_io_handle_error_with(inner, handler, env);
  sz_release(inner);
  return io;
}


/* A finalizer that takes several scheduler steps. */
static SzIo *slow_inc(void) {
  return fm_drop(fm_drop(pure_drop(NULL), cont_pure_unit, NULL), cont_delay_inc,
                 NULL);
}




static SzIo *attempt_drop(SzIo *inner) {
  SzIo *io = sz_io_attempt(inner);
  sz_release(inner);
  return io;
}
static SzIo *lang_use_ok(void *acquired, void *env) {
  (void)env;
  (void)acquired;
  return sz_io_println_cstr("lang-resource-used");
}
static SzIo *lang_use_println_env(void *acquired, void *env) {
  (void)acquired;
  return sz_io_println((SzString *)sz_list_head((SzList *)env));
}
static SzIo *lang_use_fail(void *acquired, void *env) {
  (void)env;
  (void)acquired;
  return sz_io_fail_cstr("lang-use-failed");
}

static int ensured_flag = 0;
static void *ensure_mark_thunk(void *env) {
  (void)env;
  ensured_flag = 1;
  return NULL;
}

static SzIo *lang_use_sleep(void *acquired, void *env) {
  (void)env;
  (void)acquired;
  return sz_io_sleep_ms(100);
}

static int lang_used = 0;
static SzIo *lang_use_mark(void *acquired, void *env) {
  (void)acquired;
  (void)env;
  lang_used = 1;
  return pure_drop(NULL);
}

static int lang_use_stepped = 0;
static void *use_step_thunk(void *env) {
  (void)env;
  lang_use_stepped = 1;
  return NULL;
}
static SzIo *lang_use_step(void *acquired, void *env) {
  (void)acquired;
  (void)env;
  return sz_io_delay(use_step_thunk, NULL);
}

static SzIo *fiber_interrupt_direct(void *fiber, void *env) {
  (void)env;
  return sz_fiber_interrupt(fiber);
}

static SzIo *stream_bang(void *v, void *env) {
  (void)env;
  SzString *bang = sz_string_from_cstr("!");
  SzString *out = sz_string_concat((SzString *)v, bang);
  sz_release(bang);
  return pure_drop(out);
}

static int foreach_hits = 0;

static SzIo *foreach_fail_second(void *v, void *env) {
  (void)env;
  foreach_hits++;
  if (foreach_hits >= 2)
    return sz_io_fail_cstr("foreach-boom");
  sz_retain(v);
  return pure_drop(v);
}

static SzIo *foreach_unit(void *v, void *env) {
  (void)v;
  (void)env;
  foreach_hits++;
  return pure_drop(NULL);
}

static int64_t stream_nonempty(void *v, void *env) {
  (void)env;
  return sz_string_len((SzString *)v) > 0;
}

static void *stream_bang_sync(void *v, void *env) {
  (void)env;
  SzString *bang = sz_string_from_cstr("!");
  SzString *out = sz_string_concat((SzString *)v, bang);
  sz_release(bang);
  return out;
}

static int64_t stream_str_is(void *v, void *env) {
  return strcmp(sz_string_cstr((SzString *)v), (const char *)env) == 0;
}

static int64_t stream_str_is_not(void *v, void *env) {
  return strcmp(sz_string_cstr((SzString *)v), (const char *)env) != 0;
}

static int64_t stream_empty(void *v, void *env) {
  (void)env;
  return sz_string_len((SzString *)v) == 0;
}

static int64_t stream_even_i64(void *v, void *env) {
  (void)env;
  return (sz_unbox_i64(v) & 1) == 0;
}

static int64_t stream_gt5_i64(void *v, void *env) {
  (void)env;
  return sz_unbox_i64(v) > 5;
}

static int64_t stream_eq1_i64(void *v, void *env) {
  (void)env;
  return sz_unbox_i64(v) == 1;
}

static int64_t stream_pred_false(void *v, void *env) {
  (void)v;
  (void)env;
  return 0;
}

static void *stream_dup(void *v, void *env) {
  (void)env;
  return sz_stream_concat(sz_stream_emit(v), sz_stream_emit(v));
}

static void *stream_scan_concat(void *pack, void *env) {
  SzPair *p = (SzPair *)pack;
  (void)env;
  return sz_string_concat((SzString *)p->left, (SzString *)p->right);
}

static void *stream_fold_concat(void *pack, void *env) {
  return stream_scan_concat(pack, env);
}

static void *stream_list_dup(void *v, void *env) {
  SzList *nil = sz_list_nil();
  SzList *one;
  SzList *two;
  (void)env;
  one = sz_list_cons(v, nil);
  sz_release(nil);
  two = sz_list_cons(v, one);
  sz_release(one);
  return two;
}

static void *stream_list_keep(void *v, void *env) {
  SzList *nil;
  SzList *one;
  (void)env;
  if (sz_string_len((SzString *)v) == 0)
    return sz_list_nil();
  nil = sz_list_nil();
  one = sz_list_cons(v, nil);
  sz_release(nil);
  return one;
}

static void *stream_emit_keep(void *v, void *env) {
  (void)env;
  if (sz_string_len((SzString *)v) == 0)
    return sz_stream_nil();
  return sz_stream_emit(v);
}

static int iterate_calls = 0;
static void *stream_inc_count(void *v, void *env) {
  (void)env;
  iterate_calls++;
  return sz_box_i64(sz_unbox_i64(v) + 1);
}

static void *stream_zip_concat(void *pack, void *env) {
  SzPair *p = (SzPair *)pack;
  (void)env;
  return sz_string_concat((SzString *)p->left, (SzString *)p->right);
}

static int tap_n;

static SzIo *stream_tap_count(void *v, void *env) {
  (void)v;
  (void)env;
  tap_n += 1;
  return pure_drop(NULL);
}

static void *stream_inc(void *v, void *env) {
  (void)env;
  return sz_box_i64(sz_unbox_i64(v) + 1);
}

static void *stream_unfold_step(void *v, void *env) {
  int64_t n = sz_unbox_i64(v);
  void *a;
  void *next;
  SzPair *p;
  SzList *nil;
  SzList *xs;
  (void)env;
  if (n >= 3)
    return sz_list_nil();
  a = sz_box_i64(n);
  next = sz_box_i64(n + 1);
  p = sz_pair_new(a, next);
  sz_release(a);
  sz_release(next);
  nil = sz_list_nil();
  xs = sz_list_cons(p, nil);
  sz_release(nil);
  sz_release(p);
  return xs;
}

static SzString *serve_req_path(void *req) {
  SzPair *p = (SzPair *)req;
  return p && p->left ? (SzString *)p->left : (SzString *)req;
}

static SzIo *tcp_close_sock(void *value, void *env) {
  (void)value;
  return sz_net_tcp_close((SzNetSock *)env);
}

static SzString *http_resp_body(void *resp) {
  SzPair *p = (SzPair *)resp;
  SzPair *inner;
  if (!p || !p->right)
    return NULL;
  inner = (SzPair *)p->right;
  return inner->right ? (SzString *)inner->right : NULL;
}

static int64_t http_resp_status(void *resp) {
  SzPair *p = (SzPair *)resp;
  return p && p->left ? sz_unbox_i64(p->left) : -1;
}

static const char *http_resp_body_cstr(void *resp) {
  SzString *s = http_resp_body(resp);
  return s ? sz_string_cstr(s) : "";
}

static const char *http_resp_hdr(void *resp, const char *name) {
  SzPair *p = (SzPair *)resp;
  SzPair *inner = p ? (SzPair *)p->right : NULL;
  SzMap *h = inner ? (SzMap *)inner->left : NULL;
  SzString *k;
  void *v;
  if (!name)
    return "";
  k = sz_string_from_cstr(name);
  v = sz_map_get_or(h, k, NULL);
  sz_release(k);
  return v ? sz_string_cstr((SzString *)v) : "";
}

static SzIo *http_ok(SzString *body) {
  void *resp = sz_net_http_resp(200, NULL, body);
  sz_release(body);
  return pure_drop(resp);
}

static SzIo *serve_path_ok(void *path, void *env) {
  SzString *prefix;
  SzString *out;
  (void)env;
  prefix = sz_string_from_cstr("ok:");
  out = sz_string_concat(prefix, serve_req_path(path));
  sz_release(prefix);
  return http_ok(out);
}

static SzIo *serve_echo_req(void *req, void *env) {
  SzPair *p = (SzPair *)req;
  SzPair *inner = p ? (SzPair *)p->right : NULL;
  const char *path = p && p->left ? sz_string_cstr((SzString *)p->left) : "";
  const char *method = inner && inner->left ? sz_string_cstr((SzString *)inner->left) : "";
  SzPair *payload = inner ? (SzPair *)inner->right : NULL;
  const char *body = payload && payload->right ? sz_string_cstr((SzString *)payload->right) : "";
  char buf[2048];
  (void)env;
  snprintf(buf, sizeof buf, "%s:%s:%s", method, path, body);
  return http_ok(sz_string_from_cstr(buf));
}

static int g_serve_fail_n;

static SzIo *serve_fail_then_ok(void *path, void *env) {
  (void)env;
  if (g_serve_fail_n++ == 0)
    return sz_io_fail_cstr("handler boom");
  return http_ok(
      sz_string_concat(sz_string_from_cstr("ok:"), serve_req_path(path)));
}

static SzIo *serve_big_ok(void *path, void *env) {
  enum { N = 4 * 1024 * 1024 };
  char *blob;
  (void)path;
  (void)env;
  blob = (char *)malloc(N);
  assert(blob);
  memset(blob, 'x', N);
  {
    SzString *s = sz_string_from_bytes(blob, N);
    free(blob);
    return http_ok(s);
  }
}

static SzIo *serve_padded_ok(void *path, void *env) {
  enum { N = 64 * 1024 };
  char *blob;
  SzString *s;
  (void)path;
  (void)env;
  blob = (char *)malloc(N);
  assert(blob);
  memset(blob, 'x', N);
  memcpy(blob, "ok:/x", 5);
  s = sz_string_from_bytes(blob, N);
  free(blob);
  return http_ok(s);
}

static SzIo *serve_not_found(void *path, void *env) {
  SzString *k = sz_string_from_cstr("X-Trace");
  SzString *v = sz_string_from_cstr("miss");
  SzString *body = sz_string_from_cstr("missing");
  SzMap *h = sz_map_set(NULL, k, v, 1);
  void *resp;
  (void)path;
  (void)env;
  resp = sz_net_http_resp(404, h, body);
  sz_release(k);
  sz_release(v);
  sz_release(h);
  sz_release(body);
  return pure_drop(resp);
}

enum { SERVE_LEAK_N = 10000 };
static int g_serve_rounds;
static size_t g_serve_bytes[2];
static size_t g_serve_count[2];
static size_t g_serve_raw[2];
static size_t g_serve_io[2];

static SzIo *serve_leak_ok(void *path, void *env) {
  int slot = -1;
  g_serve_rounds++;
  if (g_serve_rounds == 8)
    slot = 0;
  else if (g_serve_rounds == SERVE_LEAK_N)
    slot = 1;
  if (slot >= 0) {
    sz_alloc_stats(&g_serve_bytes[slot], &g_serve_count[slot]);
    sz_alloc_kind_stats(SZ_RC_RAW, NULL, &g_serve_raw[slot]);
    sz_alloc_kind_stats(SZ_RC_IO, NULL, &g_serve_io[slot]);
  }
  if (g_serve_rounds < SERVE_LEAK_N)
    sz_testrt_net_queue_request("/x");
  return serve_path_ok(path, env);
}

static int write_app_cert(const char *cert_path, const char *key_path, const char *cn) {
  EVP_PKEY *pkey;
  X509 *cert;
  X509_NAME *name;
  X509_EXTENSION *ext;
  X509V3_CTX v3;
  FILE *cf = NULL;
  FILE *kf = NULL;
  char san[128];
  int ok = 0;
  pkey = EVP_EC_gen("prime256v1");
  cert = X509_new();
  if (!pkey || !cert)
    goto done;
  if (X509_set_version(cert, 2) != 1)
    goto done;
  if (!ASN1_INTEGER_set(X509_get_serialNumber(cert), 7))
    goto done;
  if (!X509_gmtime_adj(X509_get_notBefore(cert), 0))
    goto done;
  if (!X509_gmtime_adj(X509_get_notAfter(cert), 60 * 60 * 24 * 365))
    goto done;
  if (X509_set_pubkey(cert, pkey) != 1)
    goto done;
  name = X509_get_subject_name(cert);
  if (!X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (unsigned char *)cn, -1, -1, 0))
    goto done;
  if (X509_set_issuer_name(cert, name) != 1)
    goto done;
  X509V3_set_ctx_nodb(&v3);
  X509V3_set_ctx(&v3, cert, cert, NULL, NULL, 0);
  snprintf(san, sizeof san, "DNS:%s,IP:127.0.0.1", cn);
  ext = X509V3_EXT_conf_nid(NULL, &v3, NID_subject_alt_name, san);
  if (!ext)
    goto done;
  if (X509_add_ext(cert, ext, -1) != 1) {
    X509_EXTENSION_free(ext);
    goto done;
  }
  X509_EXTENSION_free(ext);
  if (X509_sign(cert, pkey, EVP_sha256()) <= 0)
    goto done;
  cf = fopen(cert_path, "w");
  kf = fopen(key_path, "w");
  if (!cf || !kf)
    goto files;
  if (PEM_write_X509(cf, cert) != 1 || PEM_write_PrivateKey(kf, pkey, NULL, NULL, 0, NULL, NULL) != 1)
    goto files;
  ok = 1;
files:
  if (cf)
    fclose(cf);
  if (kf)
    fclose(kf);
done:
  X509_free(cert);
  EVP_PKEY_free(pkey);
  return ok;
}

struct TlsFileCheck {
  int port;
  const char *ca;
  int ok;
  char body[256];
};

static void *tls_file_client(void *arg) {
  struct TlsFileCheck *ck = (struct TlsFileCheck *)arg;
  SSL_CTX *ctx;
  SSL *ssl;
  int fd = -1;
  int i;
  struct sockaddr_in addr;
  const char *req = "GET /x HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
  char buf[1024];
  size_t total = 0;
  ck->ok = 0;
  ck->body[0] = '\0';
  ctx = SSL_CTX_new(TLS_client_method());
  if (!ctx)
    return NULL;
  if (SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) != 1 ||
      SSL_CTX_load_verify_locations(ctx, ck->ca, NULL) != 1) {
    SSL_CTX_free(ctx);
    return NULL;
  }
  SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)ck->port);
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  for (i = 0; i < 100; i++) {
    sleep_us(10000);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
      continue;
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0)
      break;
    close(fd);
    fd = -1;
  }
  if (fd < 0) {
    SSL_CTX_free(ctx);
    return NULL;
  }
  ssl = SSL_new(ctx);
  if (!ssl || SSL_set_fd(ssl, fd) != 1 || SSL_set1_host(ssl, "localhost") != 1 ||
      SSL_connect(ssl) != 1 || SSL_get_verify_result(ssl) != X509_V_OK) {
    if (ssl)
      SSL_free(ssl);
    close(fd);
    SSL_CTX_free(ctx);
    return NULL;
  }
  if (SSL_write(ssl, req, (int)strlen(req)) > 0) {
    int n;
    while (total + 1 < sizeof buf && (n = SSL_read(ssl, buf + total, (int)(sizeof buf - 1 - total))) > 0)
      total += (size_t)n;
    buf[total] = '\0';
    if (strstr(buf, "ok:/x")) {
      snprintf(ck->body, sizeof ck->body, "ok:/x");
      ck->ok = 1;
    }
  }
  SSL_shutdown(ssl);
  SSL_free(ssl);
  close(fd);
  SSL_CTX_free(ctx);
  return NULL;
}

static void *live_get_client(void *arg) {
  int port = *(int *)arg;
  int fd = -1;
  int i;
  struct sockaddr_in addr;
  char req[128];
  static char buf[1024];
  ssize_t n;
  size_t total = 0;
  memset(buf, 0, sizeof buf);
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  snprintf(req, sizeof req,
           "GET /x HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
  for (i = 0; i < 50; i++) {
    sleep_us(10000);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
      continue;
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0)
      break;
    close(fd);
    fd = -1;
  }
  if (fd < 0)
    return NULL;
  if (write(fd, req, strlen(req)) < 0) {
    close(fd);
    return NULL;
  }
  while (total + 1 < sizeof buf &&
         (n = read(fd, buf + total, sizeof buf - 1 - total)) > 0)
    total += (size_t)n;
  close(fd);
  return buf;
}

static void *two_live_gets(void *arg) {
  live_get_client(arg);
  return live_get_client(arg);
}

static void *live_get_client_v6(void *arg) {
  int port = *(int *)arg;
  int fd = -1;
  int i;
  struct sockaddr_in6 addr;
  char req[128];
  static char buf[1024];
  ssize_t n;
  size_t total = 0;
  memset(buf, 0, sizeof buf);
  memset(&addr, 0, sizeof addr);
  addr.sin6_family = AF_INET6;
  addr.sin6_port = htons((uint16_t)port);
  if (inet_pton(AF_INET6, "::1", &addr.sin6_addr) != 1)
    return NULL;
  snprintf(req, sizeof req,
           "GET /x HTTP/1.0\r\nHost: [::1]\r\nConnection: close\r\n\r\n");
  for (i = 0; i < 50; i++) {
    sleep_us(10000);
    fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0)
      continue;
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0)
      break;
    close(fd);
    fd = -1;
  }
  if (fd < 0)
    return NULL;
  if (write(fd, req, strlen(req)) < 0) {
    close(fd);
    return NULL;
  }
  while (total + 1 < sizeof buf &&
         (n = read(fd, buf + total, sizeof buf - 1 - total)) > 0)
    total += (size_t)n;
  close(fd);
  return buf;
}

static void *two_live_gets_v6(void *arg) {
  live_get_client_v6(arg);
  return live_get_client_v6(arg);
}

static void *delayed_live_get(void *arg) {
  sleep_us(1200000);
  return live_get_client(arg);
}

static void *connect_hold(void *arg) {
  int port = *(int *)arg;
  int fd = -1;
  int i;
  struct sockaddr_in addr;
  char buf[8];
  ssize_t n;
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  for (i = 0; i < 50; i++) {
    sleep_us(10000);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
      continue;
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0)
      break;
    close(fd);
    fd = -1;
  }
  if (fd < 0)
    return NULL;
  while ((n = read(fd, buf, sizeof buf)) > 0)
    ;
  close(fd);
  return (void *)1;
}

static void *get_then_hold(void *arg) {
  int port = *(int *)arg;
  int fd = -1;
  int i;
  int rcv = 2048;
  struct sockaddr_in addr;
  char req[128];
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  snprintf(req, sizeof req,
           "GET /x HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
  for (i = 0; i < 50; i++) {
    sleep_us(10000);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
      continue;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0)
      break;
    close(fd);
    fd = -1;
  }
  if (fd < 0)
    return NULL;
  if (write(fd, req, strlen(req)) < 0) {
    close(fd);
    return NULL;
  }
  sleep_us(2500000);
  close(fd);
  return (void *)1;
}

static void *get_then_rst(void *arg) {
  int port = *(int *)arg;
  int fd = -1;
  int i;
  struct sockaddr_in addr;
  struct linger lin;
  char req[128];
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  snprintf(req, sizeof req,
           "GET /x HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
  lin.l_onoff = 1;
  lin.l_linger = 0;
  for (i = 0; i < 50; i++) {
    sleep_us(10000);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
      continue;
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0)
      break;
    close(fd);
    fd = -1;
  }
  if (fd < 0)
    return NULL;
  setsockopt(fd, SOL_SOCKET, SO_LINGER, &lin, sizeof lin);
  if (write(fd, req, strlen(req)) < 0) {
    close(fd);
    return NULL;
  }
  close(fd);
  return (void *)1;
}

static void *listen_close(void *arg) {
  int port = *(int *)arg;
  int fd;
  int client;
  int one = 1;
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return (void *)0;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 ||
      listen(fd, 1) != 0) {
    close(fd);
    return (void *)0;
  }
  client = accept(fd, NULL, NULL);
  if (client >= 0)
    close(client);
  close(fd);
  return (void *)1;
}

static void *connect_close(void *arg) {
  int port = *(int *)arg;
  int fd = -1;
  int i;
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  for (i = 0; i < 50; i++) {
    sleep_us(10000);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
      continue;
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0)
      break;
    close(fd);
    fd = -1;
  }
  if (fd >= 0)
    close(fd);
  return (void *)1;
}

static void *soon_live_get(void *arg) {
  sleep_us(80000);
  return live_get_client(arg);
}

static void *ipv6_http_once(void *arg) {
  int port = *(int *)arg;
  int fd, cfd;
  int one = 1;
  struct sockaddr_in6 addr;
  char buf[512];
  const char *resp = "HTTP/1.0 200 OK\r\n\r\nok:/x";
  ssize_t n;
  fd = socket(AF_INET6, SOCK_STREAM, 0);
  if (fd < 0)
    return NULL;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  memset(&addr, 0, sizeof addr);
  addr.sin6_family = AF_INET6;
  addr.sin6_port = htons((uint16_t)port);
  if (inet_pton(AF_INET6, "::1", &addr.sin6_addr) != 1) {
    close(fd);
    return NULL;
  }
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 1) != 0) {
    close(fd);
    return NULL;
  }
  cfd = accept(fd, NULL, NULL);
  close(fd);
  if (cfd < 0)
    return NULL;
  n = read(cfd, buf, sizeof buf);
  (void)n;
  if (write(cfd, resp, strlen(resp)) < 0) {
    close(cfd);
    return NULL;
  }
  close(cfd);
  return (void *)1;
}

static void *ipv4_http_once(void *arg) {
  int port = *(int *)arg;
  int fd, cfd;
  int one = 1;
  struct sockaddr_in addr;
  char buf[512];
  const char *resp = "HTTP/1.0 200 OK\r\n\r\nok:/x";
  ssize_t n;
  fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return NULL;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 1) != 0) {
    close(fd);
    return NULL;
  }
  cfd = accept(fd, NULL, NULL);
  close(fd);
  if (cfd < 0)
    return NULL;
  n = read(cfd, buf, sizeof buf);
  (void)n;
  if (write(cfd, resp, strlen(resp)) < 0) {
    close(cfd);
    return NULL;
  }
  close(cfd);
  return (void *)1;
}

static void *ipv4_http_hold(void *arg) {
  int port = *(int *)arg;
  int fd, cfd;
  int one = 1;
  struct sockaddr_in addr;
  char buf[512];
  ssize_t n;
  fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return NULL;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 1) != 0) {
    close(fd);
    return NULL;
  }
  cfd = accept(fd, NULL, NULL);
  close(fd);
  if (cfd < 0)
    return NULL;
  n = read(cfd, buf, sizeof buf);
  (void)n;
  while ((n = read(cfd, buf, sizeof buf)) > 0)
    ;
  close(cfd);
  return (void *)1;
}

static volatile int g_peer_flag;
static int64_t g_pipe_pid;

static SzIo *pipe_write_hello(void *value, void *env) {
  SzString *msg = sz_string_from_cstr("hello");
  SzIo *io;
  (void)value;
  (void)env;
  io = sz_sys_child_write(g_pipe_pid, msg);
  sz_release(msg);
  return io;
}

static SzIo *assert_peer_quiet(void *value, void *env) {
  (void)value;
  (void)env;
  assert(g_peer_flag == 0);
  return pure_drop(NULL);
}

static void *pipe_late_write(void *arg) {
  int fd = *(int *)arg;
  sleep_us(40000);
  g_peer_flag = 1;
  if (write(fd, "x", 1) < 0)
    return NULL;
  return NULL;
}

static void *live_get_client_late(void *arg) {
  sleep_us(50000);
  g_peer_flag = 1;
  return live_get_client(arg);
}

static SzIo *after_sleep_http(void *value, void *env) {
  (void)value;
  return sz_net_http_get((SzString *)env, NULL);
}

static SzIo *after_sleep_dns_http(void *value, void *env) {
  (void)value;
  return both_drop(
      sz_net_http_get((SzString *)env, NULL),
      fm_drop(sz_io_println_cstr("peer"), assert_peer_quiet, NULL));
}

static SzIo *exec_then_flag(void *value, void *env) {
  (void)env;
  g_peer_flag = 1;
  return pure_drop(value);
}

static void *dns_late_a(void *arg) {
  int fd = *(int *)arg;
  uint8_t buf[512];
  uint8_t ans[16];
  struct sockaddr_in from;
  socklen_t flen;
  ssize_t n;
  int i;
  memset(ans, 0, sizeof ans);
  ans[0] = 0xC0;
  ans[1] = 0x0C;
  ans[3] = 1;
  ans[5] = 1;
  ans[9] = 60;
  ans[11] = 4;
  ans[12] = 127;
  ans[15] = 1;
  for (i = 0; i < 2; i++) {
    flen = sizeof from;
    n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &flen);
    sleep_us(40000);
    if (i == 0)
      g_peer_flag = 1;
    if (n < 12)
      return NULL;
    if (dns_qtype_of(buf, n) == 1) {
      if ((size_t)n + 16 > sizeof buf)
        return NULL;
      dns_set_qr(buf, 1);
      memcpy(buf + n, ans, 16);
      if (sendto(fd, buf, (size_t)n + 16, 0, (struct sockaddr *)&from, flen) < 0)
        return NULL;
    } else {
      dns_set_qr(buf, 0);
      if (sendto(fd, buf, (size_t)n, 0, (struct sockaddr *)&from, flen) < 0)
        return NULL;
    }
  }
  return NULL;
}

static void *dns_late_cname(void *arg) {
  int fd = *(int *)arg;
  uint8_t buf[512];
  uint8_t cname[26];
  uint8_t ans[16];
  struct sockaddr_in from;
  socklen_t flen;
  ssize_t n;
  int i;
  memset(cname, 0, sizeof cname);
  cname[0] = 0xC0;
  cname[1] = 0x0C;
  cname[3] = 5;
  cname[5] = 1;
  cname[9] = 60;
  cname[11] = 14;
  cname[12] = 1;
  cname[13] = 'a';
  cname[14] = 5;
  memcpy(cname + 15, "scuzz", 5);
  cname[20] = 4;
  memcpy(cname + 21, "test", 4);
  memset(ans, 0, sizeof ans);
  ans[0] = 0xC0;
  ans[1] = 0x0C;
  ans[3] = 1;
  ans[5] = 1;
  ans[9] = 60;
  ans[11] = 4;
  ans[12] = 127;
  ans[15] = 1;
  for (i = 0; i < 4; i++) {
    flen = sizeof from;
    n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &flen);
    sleep_us(40000);
    if (i == 0)
      g_peer_flag = 1;
    if (n < 12)
      return NULL;
    if (n > 13 && buf[12] == 1 && buf[13] == 'a') {
      if (dns_qtype_of(buf, n) == 1) {
        if ((size_t)n + 16 > sizeof buf)
          return NULL;
        dns_set_qr(buf, 1);
        memcpy(buf + n, ans, 16);
        if (sendto(fd, buf, (size_t)n + 16, 0, (struct sockaddr *)&from, flen) < 0)
          return NULL;
      } else {
        dns_set_qr(buf, 0);
        if (sendto(fd, buf, (size_t)n, 0, (struct sockaddr *)&from, flen) < 0)
          return NULL;
      }
    } else {
      if ((size_t)n + 26 > sizeof buf)
        return NULL;
      dns_set_qr(buf, 1);
      memcpy(buf + n, cname, 26);
      if (sendto(fd, buf, (size_t)n + 26, 0, (struct sockaddr *)&from, flen) < 0)
        return NULL;
    }
  }
  return NULL;
}

static void *dns_late_aaaa(void *arg) {
  int fd = *(int *)arg;
  uint8_t buf[512];
  uint8_t ans[28];
  struct sockaddr_in from;
  socklen_t flen;
  ssize_t n;
  int i;
  memset(ans, 0, sizeof ans);
  ans[0] = 0xC0;
  ans[1] = 0x0C;
  ans[3] = 28;
  ans[5] = 1;
  ans[9] = 60;
  ans[11] = 16;
  ans[27] = 1;
  for (i = 0; i < 2; i++) {
    flen = sizeof from;
    n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &flen);
    sleep_us(40000);
    if (i == 0)
      g_peer_flag = 1;
    if (n < 12)
      return NULL;
    if (dns_qtype_of(buf, n) == 28) {
      if ((size_t)n + 28 > sizeof buf)
        return NULL;
      dns_set_qr(buf, 1);
      memcpy(buf + n, ans, 28);
      if (sendto(fd, buf, (size_t)n + 28, 0, (struct sockaddr *)&from, flen) < 0)
        return NULL;
    } else {
      dns_set_qr(buf, 0);
      if (sendto(fd, buf, (size_t)n, 0, (struct sockaddr *)&from, flen) < 0)
        return NULL;
    }
  }
  return NULL;
}

static void *dns_he_dead_a(void *arg) {
  int fd = *(int *)arg;
  uint8_t buf[512];
  uint8_t a[16];
  uint8_t aaaa[28];
  struct sockaddr_in from;
  socklen_t flen;
  ssize_t n;
  int i;
  memset(a, 0, sizeof a);
  a[0] = 0xC0;
  a[1] = 0x0C;
  a[3] = 1;
  a[5] = 1;
  a[9] = 60;
  a[11] = 4;
  a[12] = 192;
  a[14] = 2;
  a[15] = 1;
  memset(aaaa, 0, sizeof aaaa);
  aaaa[0] = 0xC0;
  aaaa[1] = 0x0C;
  aaaa[3] = 28;
  aaaa[5] = 1;
  aaaa[9] = 60;
  aaaa[11] = 16;
  aaaa[27] = 1;
  for (i = 0; i < 2; i++) {
    flen = sizeof from;
    n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &flen);
    sleep_us(40000);
    if (n < 12)
      return NULL;
    if (dns_qtype_of(buf, n) == 1) {
      if ((size_t)n + 16 > sizeof buf)
        return NULL;
      dns_set_qr(buf, 1);
      memcpy(buf + n, a, 16);
      if (sendto(fd, buf, (size_t)n + 16, 0, (struct sockaddr *)&from, flen) < 0)
        return NULL;
    } else {
      if ((size_t)n + 28 > sizeof buf)
        return NULL;
      dns_set_qr(buf, 1);
      memcpy(buf + n, aaaa, 28);
      if (sendto(fd, buf, (size_t)n + 28, 0, (struct sockaddr *)&from, flen) < 0)
        return NULL;
    }
  }
  return NULL;
}

/* AAAA NXDOMAIN first, then A 127.0.0.1. */
static void *dns_aaaa_nxdomain_then_a(void *arg) {
  int fd = *(int *)arg;
  uint8_t buf[512];
  uint8_t held[512];
  uint8_t ans[16];
  struct sockaddr_in from;
  struct sockaddr_in held_from;
  socklen_t flen;
  socklen_t held_flen = 0;
  ssize_t n;
  ssize_t held_n = 0;
  int got_aaaa = 0;
  int got_a = 0;
  memset(ans, 0, sizeof ans);
  ans[0] = 0xC0;
  ans[1] = 0x0C;
  ans[3] = 1;
  ans[5] = 1;
  ans[9] = 60;
  ans[11] = 4;
  ans[12] = 127;
  ans[15] = 1;
  while (!got_aaaa || !got_a) {
    flen = sizeof from;
    n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &flen);
    if (n < 12)
      return NULL;
    if (dns_qtype_of(buf, n) == 28) {
      dns_set_qr(buf, 0);
      buf[3] = (uint8_t)((buf[3] & 0xF0) | 3);
      if (sendto(fd, buf, (size_t)n, 0, (struct sockaddr *)&from, flen) < 0)
        return NULL;
      got_aaaa = 1;
      if (held_n >= 12) {
        if ((size_t)held_n + 16 > sizeof held)
          return NULL;
        dns_set_qr(held, 1);
        memcpy(held + held_n, ans, 16);
        if (sendto(fd, held, (size_t)held_n + 16, 0,
                   (struct sockaddr *)&held_from, held_flen) < 0)
          return NULL;
        got_a = 1;
        held_n = 0;
      }
    } else if (dns_qtype_of(buf, n) == 1) {
      if (!got_aaaa) {
        if ((size_t)n > sizeof held)
          return NULL;
        memcpy(held, buf, (size_t)n);
        held_n = n;
        held_from = from;
        held_flen = flen;
      } else {
        if ((size_t)n + 16 > sizeof buf)
          return NULL;
        dns_set_qr(buf, 1);
        memcpy(buf + n, ans, 16);
        if (sendto(fd, buf, (size_t)n + 16, 0, (struct sockaddr *)&from, flen) <
            0)
          return NULL;
        got_a = 1;
      }
    }
  }
  return NULL;
}

static void *dns_he_v4_loopback(void *arg) {
  int fd = *(int *)arg;
  uint8_t buf[512];
  uint8_t a[16];
  uint8_t aaaa[28];
  struct sockaddr_in from;
  socklen_t flen;
  ssize_t n;
  int i;
  memset(a, 0, sizeof a);
  a[0] = 0xC0;
  a[1] = 0x0C;
  a[3] = 1;
  a[5] = 1;
  a[9] = 60;
  a[11] = 4;
  a[12] = 127;
  a[15] = 1;
  memset(aaaa, 0, sizeof aaaa);
  aaaa[0] = 0xC0;
  aaaa[1] = 0x0C;
  aaaa[3] = 28;
  aaaa[5] = 1;
  aaaa[9] = 60;
  aaaa[11] = 16;
  aaaa[27] = 1;
  for (i = 0; i < 2; i++) {
    flen = sizeof from;
    n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &flen);
    sleep_us(40000);
    if (n < 12)
      return NULL;
    if (dns_qtype_of(buf, n) == 1) {
      if ((size_t)n + 16 > sizeof buf)
        return NULL;
      dns_set_qr(buf, 1);
      memcpy(buf + n, a, 16);
      if (sendto(fd, buf, (size_t)n + 16, 0, (struct sockaddr *)&from, flen) < 0)
        return NULL;
    } else {
      if ((size_t)n + 28 > sizeof buf)
        return NULL;
      dns_set_qr(buf, 1);
      memcpy(buf + n, aaaa, 28);
      if (sendto(fd, buf, (size_t)n + 28, 0, (struct sockaddr *)&from, flen) < 0)
        return NULL;
    }
  }
  return NULL;
}

static void dns_set_ar(uint8_t *buf, uint16_t arcount) {
  buf[10] = (uint8_t)(arcount >> 8);
  buf[11] = (uint8_t)arcount;
}

static void *dns_glue_only(void *arg) {
  int fd = *(int *)arg;
  uint8_t buf[512];
  uint8_t a[16];
  uint8_t aaaa[28];
  struct sockaddr_in from;
  socklen_t flen;
  ssize_t n;
  int i;
  memset(a, 0, sizeof a);
  a[0] = 0xC0;
  a[1] = 0x0C;
  a[3] = 1;
  a[5] = 1;
  a[9] = 60;
  a[11] = 4;
  a[12] = 127;
  a[15] = 1;
  memset(aaaa, 0, sizeof aaaa);
  aaaa[0] = 0xC0;
  aaaa[1] = 0x0C;
  aaaa[3] = 28;
  aaaa[5] = 1;
  aaaa[9] = 60;
  aaaa[11] = 16;
  aaaa[27] = 1;
  for (i = 0; i < 2; i++) {
    flen = sizeof from;
    n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &flen);
    if (n < 12)
      return NULL;
    dns_set_qr(buf, 0);
    if (dns_qtype_of(buf, n) == 1) {
      if ((size_t)n + 16 > sizeof buf)
        return NULL;
      dns_set_ar(buf, 1);
      memcpy(buf + n, a, 16);
      if (sendto(fd, buf, (size_t)n + 16, 0, (struct sockaddr *)&from, flen) < 0)
        return NULL;
    } else {
      if ((size_t)n + 28 > sizeof buf)
        return NULL;
      dns_set_ar(buf, 1);
      memcpy(buf + n, aaaa, 28);
      if (sendto(fd, buf, (size_t)n + 28, 0, (struct sockaddr *)&from, flen) < 0)
        return NULL;
    }
  }
  return NULL;
}

static void *dns_wrong_src(void *arg) {
  int fd = *(int *)arg;
  int spoof;
  uint8_t buf[512];
  uint8_t ans[16];
  struct sockaddr_in from;
  socklen_t flen;
  ssize_t n;
  int i;
  spoof = socket(AF_INET, SOCK_DGRAM, 0);
  if (spoof < 0)
    return NULL;
  memset(ans, 0, sizeof ans);
  ans[0] = 0xC0;
  ans[1] = 0x0C;
  ans[3] = 1;
  ans[5] = 1;
  ans[9] = 60;
  ans[11] = 4;
  ans[12] = 127;
  ans[15] = 1;
  for (i = 0; i < 2; i++) {
    flen = sizeof from;
    n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &flen);
    if (n < 12) {
      close(spoof);
      return NULL;
    }
    if (dns_qtype_of(buf, n) == 1) {
      if ((size_t)n + 16 > sizeof buf) {
        close(spoof);
        return NULL;
      }
      dns_set_qr(buf, 1);
      memcpy(buf + n, ans, 16);
      if (sendto(spoof, buf, (size_t)n + 16, 0, (struct sockaddr *)&from, flen) <
          0) {
        close(spoof);
        return NULL;
      }
    } else {
      dns_set_qr(buf, 0);
      if (sendto(spoof, buf, (size_t)n, 0, (struct sockaddr *)&from, flen) < 0) {
        close(spoof);
        return NULL;
      }
    }
  }
  close(spoof);
  return NULL;
}

static void *ipv4_http_hold_complete(void *arg) {
  int port = *(int *)arg;
  int fd, cfd;
  int one = 1;
  struct sockaddr_in addr;
  char buf[512];
  const char *resp = "HTTP/1.0 200 OK\r\nContent-Length: 5\r\n\r\nok:/x";
  ssize_t n;
  fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return NULL;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 1) != 0) {
    close(fd);
    return NULL;
  }
  cfd = accept(fd, NULL, NULL);
  close(fd);
  if (cfd < 0)
    return NULL;
  n = read(cfd, buf, sizeof buf);
  (void)n;
  if (write(cfd, resp, strlen(resp)) < 0) {
    close(cfd);
    return NULL;
  }
  sleep_us(1500000);
  close(cfd);
  return (void *)1;
}

static void *ipv4_http_404(void *arg) {
  int port = *(int *)arg;
  int fd, cfd;
  int one = 1;
  struct sockaddr_in addr;
  char buf[512];
  const char *resp = "HTTP/1.0 404 Not Found\r\nContent-Length: 3\r\n\r\nerr";
  ssize_t n;
  fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return NULL;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 1) != 0) {
    close(fd);
    return NULL;
  }
  cfd = accept(fd, NULL, NULL);
  close(fd);
  if (cfd < 0)
    return NULL;
  n = read(cfd, buf, sizeof buf);
  (void)n;
  if (write(cfd, resp, strlen(resp)) < 0) {
    close(cfd);
    return NULL;
  }
  close(cfd);
  return (void *)1;
}

static void *ipv4_http_rst(void *arg) {
  int port = *(int *)arg;
  int fd, cfd;
  int one = 1;
  struct linger lin;
  struct sockaddr_in addr;
  fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return NULL;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 1) != 0) {
    close(fd);
    return NULL;
  }
  cfd = accept(fd, NULL, NULL);
  close(fd);
  if (cfd < 0)
    return NULL;
  lin.l_onoff = 1;
  lin.l_linger = 0;
  setsockopt(cfd, SOL_SOCKET, SO_LINGER, &lin, sizeof lin);
  close(cfd);
  return (void *)1;
}

static char g_http_captured[2048];

static void *capture_http_req4(void *arg) {
  int port = *(int *)arg;
  int fd, cfd;
  int one = 1;
  struct sockaddr_in addr;
  const char *resp = "HTTP/1.0 200 OK\r\nContent-Length: 2\r\n\r\nok";
  ssize_t n;
  memset(g_http_captured, 0, sizeof g_http_captured);
  fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return NULL;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 1) != 0) {
    close(fd);
    return NULL;
  }
  cfd = accept(fd, NULL, NULL);
  close(fd);
  if (cfd < 0)
    return NULL;
  n = read(cfd, g_http_captured, sizeof g_http_captured - 1);
  if (n > 0)
    g_http_captured[n] = '\0';
  if (write(cfd, resp, strlen(resp)) < 0) {
    close(cfd);
    return NULL;
  }
  close(cfd);
  return (void *)1;
}

static void *capture_http_req6(void *arg) {
  int port = *(int *)arg;
  int fd, cfd;
  int one = 1;
  struct sockaddr_in6 addr;
  const char *resp = "HTTP/1.0 200 OK\r\nContent-Length: 2\r\n\r\nok";
  ssize_t n;
  memset(g_http_captured, 0, sizeof g_http_captured);
  fd = socket(AF_INET6, SOCK_STREAM, 0);
  if (fd < 0)
    return NULL;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef IPV6_V6ONLY
  setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one);
#endif
  memset(&addr, 0, sizeof addr);
  addr.sin6_family = AF_INET6;
  addr.sin6_port = htons((uint16_t)port);
  if (inet_pton(AF_INET6, "::1", &addr.sin6_addr) != 1 ||
      bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 1) != 0) {
    close(fd);
    return NULL;
  }
  cfd = accept(fd, NULL, NULL);
  close(fd);
  if (cfd < 0)
    return NULL;
  n = read(cfd, g_http_captured, sizeof g_http_captured - 1);
  if (n > 0)
    g_http_captured[n] = '\0';
  if (write(cfd, resp, strlen(resp)) < 0) {
    close(cfd);
    return NULL;
  }
  close(cfd);
  return (void *)1;
}

typedef struct HttpRespArg {
  int port;
  const char *resp;
  int delay_ms;
} HttpRespArg;

static void *ipv4_http_resp(void *arg) {
  HttpRespArg *a = (HttpRespArg *)arg;
  int fd, cfd;
  int one = 1;
  struct sockaddr_in addr;
  char buf[512];
  ssize_t n;
  fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return NULL;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)a->port);
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 1) != 0) {
    close(fd);
    return NULL;
  }
  cfd = accept(fd, NULL, NULL);
  close(fd);
  if (cfd < 0)
    return NULL;
  n = read(cfd, buf, sizeof buf);
  (void)n;
  if (a->delay_ms > 0)
    sleep_us(a->delay_ms * 1000);
  if (write(cfd, a->resp, strlen(a->resp)) < 0) {
    close(cfd);
    return NULL;
  }
  close(cfd);
  return (void *)1;
}

static int try_bind_v4(int port) {
  int fd;
  int one = 1;
  struct sockaddr_in addr;
  fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = inet_addr("127.0.0.1");
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
    close(fd);
    return -1;
  }
  close(fd);
  return 0;
}

static void *stdin_late_write(void *arg) {
  int fd = *(int *)arg;
  sleep_us(40000);
  g_peer_flag = 1;
  if (write(fd, "hello\n", 6) < 0)
    return NULL;
  return NULL;
}

static SzIo *recover_boom(SzError *err, void *env) {
  (void)env;
  assert(err && strstr(sz_string_cstr(err->message), "boom"));
  sz_error_free(err);
  return sz_io_println_cstr("recovered");
}

static SzIo *recover_unit(SzError *err, void *env) {
  (void)env;
  assert(err && strstr(sz_string_cstr(err->message), "interrupted"));
  sz_error_free(err);
  return pure_drop(NULL);
}

static SzIo *after_ref_get(void *value, void *env) {
  (void)env;
  SzString *s = (SzString *)value;
  assert(s && strcmp(sz_string_cstr(s), "b") == 0);
  sz_release(value);
  return pure_drop(NULL);
}

static SzIo *after_ref_set(void *value, void *env) {
  (void)value;
  SzRef *r = (SzRef *)env;
  return fm_drop(sz_ref_get(r), after_ref_get, r);
}

static void *inc_i64(void *head, void *env) {
  (void)env;
  return sz_box_i64(sz_unbox_i64(head) + 1);
}

static void *fold_add_i64(void *pack, void *env) {
  SzPair *p = (SzPair *)pack;
  (void)env;
  return sz_box_i64(sz_unbox_i64(p->left) + sz_unbox_i64(p->right));
}

static void *fold_concat_pair(void *pack, void *env) {
  SzPair *p = (SzPair *)pack;
  (void)env;
  return sz_string_concat((SzString *)p->left, (SzString *)p->right);
}

static SzIo *after_ref(void *value, void *env) {
  (void)env;
  SzRef *r = (SzRef *)value;
  SzIo *io = fm_drop(sz_ref_set_cstr(r, "b"), after_ref_set, r);
  sz_release(r);
  return io;
}

static SzIo *pct_take_after_both(void *pair, void *q) {
  sz_release(pair);
  return sz_queue_take((SzQueue *)q);
}

static SzIo *pct_offer_lr_then_take(SzQueue *q) {
  return fm_drop(
      both_drop(sz_queue_offer_cstr(q, "L"), sz_queue_offer_cstr(q, "R")),
      pct_take_after_both, q);
}

static SzIo *fiber_join_cont(void *fiber, void *env) {
  (void)env;
  return sz_fiber_join(fiber);
}

static SzIo *after_fork_ignore(void *fiber, void *env) {
  (void)fiber;
  (void)env;
  return pure_drop(NULL);
}

static SzIo *fiber_join_recover(void *ignored, void *fiber) {
  (void)ignored;
  return handle_drop(sz_fiber_join(fiber), recover_unit, NULL);
}

static SzIo *fiber_interrupt_then_join(void *fiber, void *env) {
  (void)env;
  return fm_drop(sz_fiber_interrupt(fiber), fiber_join_recover, fiber);
}

static SzIo *recover_any_unit(SzError *err, void *env) {
  (void)env;
  sz_error_free(err);
  return pure_drop(NULL);
}

static SzIo *cancel_handoff_then_join(void *fiber, void *q) {
  SzString *x = sz_string_from_cstr("x");
  int hit = sz_queue_cancel_ready_handoff((SzQueue *)q, x);
  sz_release(x);
  assert(hit == 1);
  return handle_drop(sz_fiber_join(fiber), recover_unit, NULL);
}

static SzIo *after_offer_interrupt_join(void *ignored, void *fiber) {
  (void)ignored;
  return fiber_interrupt_then_join(fiber, NULL);
}

static SzIo *fork_take_offer_interrupt(void *fiber, void *q) {
  return fm_drop(sz_queue_offer_cstr((SzQueue *)q, "x"),
                 after_offer_interrupt_join, fiber);
}

static int value_is_cstr(void *v, const char *want) {
  return v && want && strcmp(sz_string_cstr((SzString *)v), want) == 0;
}

static void assert_queue_holds_x_if_take_lost(SzQueue *q, int take_won) {
  SzIoResult t;
  if (take_won) {
    assert(sz_queue_size(q) == 0);
    return;
  }
  assert(sz_queue_size(q) == 1);
  t = sz_io_unsafe_run(sz_queue_take(q));
  assert(t.ok);
  assert(value_is_cstr(t.value, "x"));
  sz_release(t.value);
}

static int retry_hits = 0;
static void *retry_count(void *env) {
  (void)env;
  retry_hits++;
  return (void *)(intptr_t)retry_hits;
}

static SzIo *retry_until_3(void *value, void *env) {
  (void)env;
  if ((intptr_t)value < 3)
    return sz_io_fail_cstr("not-yet");
  return pure_drop(value);
}

static SzIo *always_fail_cont(void *value, void *env) {
  (void)value;
  (void)env;
  return sz_io_fail_cstr("always");
}

static int64_t keep_not_b(void *head, void *env) {
  (void)env;
  return strcmp(sz_string_cstr((SzString *)head), "b") != 0;
}

static int64_t keep_a(void *head, void *env) {
  (void)env;
  return strcmp(sz_string_cstr((SzString *)head), "a") == 0;
}

static void *str_len_key(void *head, void *env) {
  (void)env;
  return sz_box_i64(sz_string_len((SzString *)head));
}

static void *str_take1(void *head, void *env) {
  (void)env;
  return sz_string_take((SzString *)head, 1);
}

static int64_t keep_none(void *head, void *env) {
  (void)head;
  (void)env;
  return 0;
}

static int64_t keep_true(void *head, void *env) {
  (void)head;
  (void)env;
  return 1;
}

static void *map_bang(void *head, void *env) {
  SzString *bang;
  SzString *out;
  (void)env;
  bang = sz_string_from_cstr("!");
  out = sz_string_concat((SzString *)head, bang);
  sz_release(bang);
  return out;
}

static void *map_singleton(void *head, void *env) {
  (void)env;
  return sz_list_cons(head, NULL);
}

static void *map_id(void *head, void *env) {
  (void)env;
  sz_retain(head);
  return head;
}

static void *map_int_to_str(void *head, void *env) {
  (void)env;
  return sz_string_from_int(sz_unbox_i64(head));
}

static void *map_dup_list(void *head, void *env) {
  (void)env;
  return sz_list_cons(head, sz_list_cons(head, sz_list_nil()));
}

static void *map_empty_list(void *head, void *env) {
  (void)head;
  (void)env;
  return sz_list_nil();
}

static SzIo *after_sleep_tag(void *value, void *env) {
  (void)value;
  return pure_drop(env);
}

static SzIo *fork_join_left(void *value, void *env) {
  (void)value;
  (void)env;
  return fm_drop(sz_io_sleep_ms(10), after_sleep_tag, (void *)(intptr_t)10);
}

static SzIo *fork_then_both(void *fiber, void *gate) {
  (void)fiber;
  return both_drop(
      fm_drop(sz_deferred_complete(gate, NULL), fork_join_left, NULL),
      fm_drop(sz_io_sleep_ms(20), after_sleep_tag, (void *)(intptr_t)20));
}

typedef struct {
  int n;
  int strings;
  int lists;
  int raw;
  int maps;
  int boxes;
  size_t bytes;
} LiveVisit;

static void live_visit_acc(void *ptr, uint32_t kind, size_t bytes, uint32_t rc,
                           void *ctx) {
  LiveVisit *v = (LiveVisit *)ctx;
  (void)ptr;
  (void)rc;
  v->n += 1;
  v->bytes += bytes;
  if (kind == SZ_RC_STRING)
    v->strings += 1;
  else if (kind == SZ_RC_LIST)
    v->lists += 1;
  else if (kind == SZ_RC_RAW)
    v->raw += 1;
  else if (kind == SZ_RC_MAP)
    v->maps += 1;
  else if (kind == SZ_RC_BOX)
    v->boxes += 1;
}

static size_t read_fd_all(int fd, char *buf, size_t cap) {
  size_t n = 0;
  if (!buf || cap == 0)
    return 0;
  while (n + 1 < cap) {
    ssize_t r = read(fd, buf + n, cap - 1 - n);
    if (r <= 0)
      break;
    n += (size_t)r;
  }
  buf[n] = '\0';
  return n;
}

static int wait_aborted(pid_t pid) {
  int st = 0;
  if (waitpid(pid, &st, 0) != pid)
    return 0;
  return WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT;
}

static void write_text(const char *path, const char *text) {
  FILE *f = fopen(path, "w");
  assert(f);
  fputs(text, f);
  fclose(f);
}

static char *slurp_path(const char *path) {
  FILE *f = fopen(path, "r");
  char *buf;
  long n;
  if (!f)
    return NULL;
  fseek(f, 0, SEEK_END);
  n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n < 0)
    n = 0;
  buf = (char *)malloc((size_t)n + 1);
  if (!buf) {
    fclose(f);
    return NULL;
  }
  n = (long)fread(buf, 1, (size_t)n, f);
  fclose(f);
  buf[n] = '\0';
  return buf;
}

static int64_t session_ok(void) { return 1; }

static int64_t session_fail(void) { return 0; }

static SzVerdict *verify_len_ok(void *tl) {
  if (sz_timeline_len(tl) >= 1)
    return sz_verdict_ok();
  return sz_verdict_fail(-1, "timeline empty");
}

static SzVerdict *verify_never(void *tl) {
  (void)tl;
  return sz_verdict_fail(0, "never holds");
}

static int64_t verify_pred_true(void *head, void *env) {
  (void)head;
  (void)env;
  return 1;
}

static int64_t verify_pred_skip_second(void *head, void *env) {
  (void)env;
  return sz_unbox_i64(head) < 1;
}

/* Verdict.every fails at the first state where the pred is false. */
static SzVerdict *verify_every_second(void *tl) {
  return sz_verdict_every(tl, (void *)verify_pred_skip_second, NULL);
}

/* Kit combo that must stay valid: and(ok, or(ok, fail)). */
static SzVerdict *verify_kit_combo(void *tl) {
  SzVerdict *every = sz_verdict_every(tl, (void *)verify_pred_true, NULL);
  SzVerdict *any = sz_verdict_any(tl, (void *)verify_pred_true, NULL);
  SzVerdict *fallback = sz_verdict_fail(0, "unused");
  return sz_verdict_and(every, sz_verdict_or(any, fallback));
}

/* Relation claim: final int signal "count" must match across the pair. */
static SzVerdict *rel_final_int_eq(void *a, void *b) {
  int64_t ai = sz_timeline_len(a) - 1;
  int64_t bi = sz_timeline_len(b) - 1;
  SzString *name = sz_string_from_cstr("count");
  int64_t av = sz_timeline_signal_int(a, ai, name);
  int64_t bv = sz_timeline_signal_int(b, bi, name);
  sz_release(name);
  if (av == bv)
    return sz_verdict_ok();
  return sz_verdict_fail(0, "final count differs across schedules");
}

static void json_expect_err(const char *src) {
  SzString *s = sz_string_from_cstr(src);
  SzAdt *r = sz_json_parse(s);
  assert(sz_adt_tag(r) == 0);
  sz_release(r);
  sz_release(s);
}

static SzAdt *json_expect_ok(const char *src) {
  SzString *s = sz_string_from_cstr(src);
  SzAdt *r = sz_json_parse(s);
  assert(sz_adt_tag(r) == 1);
  sz_release(s);
  return r;
}

static void json_expect_roundtrip(const char *src) {
  SzAdt *pr = json_expect_ok(src);
  SzAdt *sr = sz_json_stringify((SzAdt *)sz_adt_payload(pr));
  SzString *out;
  assert(sz_adt_tag(sr) == 1);
  out = (SzString *)sz_adt_payload(sr);
  assert(strcmp(sz_string_cstr(out), src) == 0);
  sz_release(sr);
  sz_release(pr);
}

static SzAdt *json_float_of(double x) {
  int64_t bits = 0;
  void *box;
  SzAdt *jf;
  memcpy(&bits, &x, sizeof bits);
  box = sz_box_float_bits(bits);
  jf = sz_adt_new(3, box);
  sz_release(box);
  return jf;
}

static void json_expect_stringify_err(SzAdt *j) {
  SzAdt *sr = sz_json_stringify(j);
  assert(sz_adt_tag(sr) == 0);
  sz_release(sr);
  sz_release(j);
}

static void expect_fs_refused_root(const char *path) {
  SzIoResult r = sz_io_unsafe_run(sz_fs_delete(sz_string_from_cstr(path)));
  assert(!r.ok);
  assert(r.error != NULL);
  assert(strstr(sz_string_cstr(r.error->message), "refused root") != NULL);
  sz_error_free(r.error);
}

static SzMap *test_header(SzMap *headers, const char *name, const char *value) {
  SzString *key = sz_string_from_cstr(name);
  SzString *text = sz_string_from_cstr(value);
  SzMap *next = sz_map_set(headers, key, text, 1);
  sz_release(key);
  sz_release(text);
  sz_release(headers);
  return next;
}

static SzIo *serve_headers(void *req, void *env) {
  SzPair *outer = (SzPair *)req;
  SzPair *method = (SzPair *)outer->right;
  SzPair *payload = (SzPair *)method->right;
  SzMap *headers = (SzMap *)payload->left;
  SzString *name = sz_string_from_cstr("authorization");
  SzString *auth = (SzString *)sz_map_get_or(headers, name, NULL);
  SzString *body = (SzString *)payload->right;
  const char *verb = sz_string_cstr(method->left);
  SzMap *response = NULL;
  void *result;
  assert(strcmp(sz_string_cstr(outer->left), "/records") == 0);
  assert(strcmp(verb, sz_string_cstr(env)) == 0);
  assert(auth && strcmp(sz_string_cstr(auth), "Bearer demo-token") == 0);
  assert(strcmp(sz_string_cstr(body),
                strcmp(verb, "POST") == 0 || strcmp(verb, "PUT") == 0 ||
                        strcmp(verb, "PATCH") == 0 ? "data" : "") == 0);
  response = test_header(response, "X-Auth", sz_string_cstr(auth));
  result = sz_net_http_resp(200, response, body);
  sz_release(response);
  sz_release(name);
  return pure_drop(result);
}

static void test_request_headers(void) {
  const char *verbs[] = {"GET", "POST", "PUT", "PATCH", "DELETE", "HEAD"};
  const char *bad_names[] = {"Bad Name", "Bad:Name", "", "Host",
                             "Content-Length", "Transfer-Encoding", "Connection"};
  int mode, i;
  for (mode = 0; mode < 3; mode++) {
    if (mode == 0) sz_testrt_install(); else sz_testrt_reset();
    for (i = 0; i < 6; i++) {
      SzString *url = sz_string_from_cstr(mode == 2 ?
          "https://127.0.0.1:18084/records" : "http://127.0.0.1:18084/records");
      SzString *body = sz_string_from_cstr("data");
      SzString *verb = sz_string_from_cstr(verbs[i]);
      SzMap *headers = test_header(NULL, "AuThOrIzAtIoN", "  Bearer demo-token\t");
      SzIo *client, *server;
      SzIoResult r;
      if (i == 0) client = sz_net_http_get(url, headers);
      else if (i == 1) client = sz_net_http_post(url, headers, body);
      else if (i == 2) client = sz_net_http_put(url, headers, body);
      else if (i == 3) client = sz_net_http_patch(url, headers, body);
      else if (i == 4) client = sz_net_http_delete(url, headers);
      else client = sz_net_http_head(url, headers);
      server = mode == 2 ? sz_net_serve_once_tls(18084, serve_headers, verb) :
                           sz_net_serve_once(18084, serve_headers, verb);
      sz_release(url);
      sz_release(body);
      sz_release(headers);
      sz_release(verb);
      r = sz_io_unsafe_run(both_drop(server, client));
      assert(r.ok);
      assert(http_resp_status(((SzPair *)r.value)->right) == 200);
      assert(strcmp(http_resp_hdr(((SzPair *)r.value)->right, "X-Auth"),
                    "Bearer demo-token") == 0);
      sz_release(r.value);
    }
    for (i = 0; i < 12; i++) {
      SzString *url = sz_string_from_cstr("http://127.0.0.1:18084/records");
      SzMap *headers = NULL;
      SzIoResult r;
      if (i < 7) headers = test_header(NULL, bad_names[i], "x");
      else if (i == 7) headers = test_header(NULL, "Authorization", "x\r\nInjected: y");
      else if (i == 8) headers = test_header(NULL, "Authorization", "x\177");
      else if (i == 9) {
        headers = test_header(NULL, "Authorization", "x");
        headers = test_header(headers, "authorization", "y");
      } else {
        SzString *key = i == 10 ? sz_string_from_bytes("A\0B", 3) : sz_string_from_cstr("A");
        SzString *value = sz_string_from_bytes("x\0y", 3);
        headers = sz_map_set(NULL, key, value, 1);
        sz_release(key);
        sz_release(value);
      }
      r = sz_io_unsafe_run(sz_net_http_get(url, headers));
      assert(!r.ok);
      assert(strstr(sz_string_cstr(r.error->message), "invalid request headers"));
      sz_release(r.error);
      sz_release(url);
      sz_release(headers);
    }
  }
  sz_testrt_reset();
}

static int64_t driver_sum;

static SzIo *driver_add(int64_t n) {
  driver_sum += n;
  return sz_io_pure(NULL);
}

static void test_driver_growth(void) {
  char name[64];
  int i;
  for (i = 0; i < 65; i++) {
    SzString *text;
    snprintf(name, sizeof name, "growth%d", i);
    text = sz_string_from_cstr(name);
    sz_driver_register(text, 1, 0, (void *)driver_add);
    sz_release(text);
  }
  for (i = 0; i < 65; i++) {
    snprintf(name, sizeof name, "growth%d %d", i, i);
    sz_driver_run_line(name);
  }
  assert(driver_sum == 64 * 65 / 2);
  sz_testrt_reset();
}

static SzIo *distance_driver(int64_t stage) {
  char key[128];
  int count = stage == 0 ? 4096 : 2;
  for (int i = 0; i < count; i++) {
    for (int j = 0; j < 3; j++) {
      SzString *text;
      int value = j == 0 ? 7 : j == 1 ? 3 : 9;
      snprintf(key, sizeof key, "dist:distance.scuzz:%d:1@%d#cmp:%d", i, i, value);
      text = sz_string_from_cstr(key);
      sz_fuzz_hit(text);
      sz_release(text);
    }
  }
  return sz_io_pure(NULL);
}

static void test_comparison_distances(void) {
  const char *path = "/tmp/scuzz_test_distance.txt";
  const char *script = "/tmp/scuzz_test_distance.json";
  SzString *name = sz_string_from_cstr("distanceSites");
  sz_testrt_reset();
  sz_driver_register(name, 1, 0, (void *)distance_driver);
  sz_release(name);
  setenv("SCUZZ_EV_TESTRT", "1", 1);
  setenv("SCUZZ_EV_DISTANCE_DUMP", path, 1);
  setenv("SCUZZ_EV_DRIVE_SCRIPT", script, 1);
  for (int stage = 0; stage < 2; stage++) {
    FILE *file = fopen(script, "w");
    SzIo *unit = sz_io_pure(NULL);
    SzIo *probe = sz_fuzz_probe(unit);
    SzIoResult result;
    char line[128], want[128];
    int count = stage == 0 ? 4096 : 2;
    assert(file);
    fputs("{\"v\":1,\"kind\":\"inject\",\"events\":[", file);
    if (stage == 1)
      fputs("{\"op\":\"drive\",\"name\":\"distanceSites\",\"args\":[0]},", file);
    fprintf(file, "{\"op\":\"drive\",\"name\":\"distanceSites\",\"args\":[%d]}]}", stage);
    fclose(file);
    result = sz_io_unsafe_run(probe);
    assert(result.ok);
    sz_release(probe);
    sz_release(unit);
    file = fopen(path, "r");
    assert(file);
    for (int i = 0; i < count; i++) {
      snprintf(want, sizeof want, "distance.scuzz:%d:1@%d#cmp 3\n", i, i);
      assert(fgets(line, sizeof line, file));
      assert(!strcmp(line, want));
    }
    assert(!fgets(line, sizeof line, file));
    fclose(file);
  }
  unsetenv("SCUZZ_EV_TESTRT");
  unsetenv("SCUZZ_EV_DISTANCE_DUMP");
  unsetenv("SCUZZ_EV_DRIVE_SCRIPT");
  unsetenv("SCUZZ_TESTRT");
  unsetenv("SCUZZ_DISTANCE_DUMP");
  unsetenv("SCUZZ_DRIVE_SCRIPT");
  sz_testrt_reset();
  remove(path);
  remove(script);
}

static int64_t closure_sum;
static int closure_pair_ok;
static int closure_verify_ran;

static SzIo *closure_add(void *tokens, void *env) {
  SzList *xs = (SzList *)tokens;
  assert(sz_unbox_i64(env) == 5);
  assert(sz_list_len(xs) == 1);
  closure_sum += atoi(sz_string_cstr((SzString *)sz_list_head(xs)));
  return sz_io_pure(NULL);
}

static SzIo *closure_pair(void *tokens, void *env) {
  SzList *xs = (SzList *)tokens;
  (void)env;
  assert(sz_list_len(xs) == 3);
  closure_pair_ok = strcmp(sz_string_cstr((SzString *)sz_list_head(xs)), "a") == 0 &&
                    strcmp(sz_string_cstr((SzString *)sz_list_head(sz_list_tail(xs))), "b") == 0 &&
                    sz_string_cstr((SzString *)sz_list_head(sz_list_tail(sz_list_tail(xs))))[0] == 0;
  return sz_io_pure(NULL);
}

static SzVerdict *closure_verify(void *tl, void *env) {
  assert(sz_unbox_i64(env) == 9);
  closure_verify_ran = 1;
  return sz_timeline_len(tl) >= 3 ? sz_verdict_ok()
                                  : sz_verdict_fail(0, "short timeline");
}

static SzVerdict *closure_rel(void *pair, void *env) {
  SzPair *p = (SzPair *)pair;
  (void)env;
  return sz_timeline_len(p->left) == sz_timeline_len(p->right)
             ? sz_verdict_ok()
             : sz_verdict_fail(0, "lengths differ");
}

/* Evaluator probe hooks: closure setup, drivers, and claims run one probe
 * under SCUZZ_EV_* env, in process. */
static void test_fuzz_probe_closures(void) {
  const char *dump = "/tmp/scuzz_test_fuzz_probe.dump";
  const char *cov = "/tmp/scuzz_test_fuzz_probe.cov";
  const char *script = "/tmp/scuzz_test_fuzz_probe.json";
  void *env5 = sz_box_i64(5);
  void *env9 = sz_box_i64(9);
  void *ctx = sz_box_i64(7);
  SzString *name;
  SzString *key;
  SzIoResult r;
  FILE *f = fopen(script, "w");
  assert(f);
  fputs("{\"v\":1,\"kind\":\"inject\",\"events\":[{\"op\":\"drive\",\"name\":\"evAdd\",\"args\":[3]},"
        "{\"op\":\"drive\",\"name\":\"evPair\",\"args\":[\"a\",\"b\"]}]}",
        f);
  fclose(f);
  remove(dump);
  remove(cov);
  sz_testrt_reset();
  sz_property_session_reset();
  setenv("SCUZZ_EV_TESTRT", "1", 1);
  setenv("SCUZZ_EV_TIMELINE_DUMP", dump, 1);
  setenv("SCUZZ_EV_COVERAGE_DUMP", cov, 1);
  setenv("SCUZZ_EV_DRIVE_SCRIPT", script, 1);
  setenv("SCUZZ_UI_RUNTIME", "headless", 1);
  unsetenv("SCUZZ_TESTRT");
  /* A key hit before the probe waits and lands first in the dump. */
  key = sz_string_from_cstr("Main:0:0:build");
  sz_fuzz_hit(key);
  sz_release(key);
  {
    SzIo *setup = sz_io_pure(ctx);
    r = sz_io_unsafe_run(sz_fuzz_setup(setup));
    assert(r.ok);
    sz_release(setup);
  }
  name = sz_string_from_cstr("evAdd");
  r = sz_io_unsafe_run(sz_fuzz_driver(name, 1, (void *)closure_add, env5));
  assert(r.ok);
  sz_release(name);
  name = sz_string_from_cstr("evPair");
  r = sz_io_unsafe_run(sz_fuzz_driver(name, 3, (void *)closure_pair, NULL));
  assert(r.ok);
  sz_release(name);
  name = sz_string_from_cstr("evLen");
  r = sz_io_unsafe_run(sz_fuzz_verify(name, (void *)closure_verify, env9));
  assert(r.ok);
  sz_release(name);
  name = sz_string_from_cstr("evRel");
  r = sz_io_unsafe_run(sz_fuzz_verify_rel(name, (void *)closure_rel, NULL));
  assert(r.ok);
  sz_release(name);
  sz_release(env5);
  sz_release(env9);
  {
    SzIo *unit = sz_io_pure(NULL);
    r = sz_io_unsafe_run(sz_fuzz_probe(unit));
    assert(r.ok);
    sz_release(unit);
  }
  assert(getenv("SCUZZ_TESTRT") && getenv("SCUZZ_TESTRT")[0] == '1');
  assert(sz_unbox_i64(sz_scenario_context()) == 7);
  assert(closure_sum == 3);
  assert(closure_pair_ok);
  assert(closure_verify_ran);
  {
    void *tl = sz_timeline_load(dump);
    SzString *setup_name = sz_string_from_cstr("setup");
    assert(tl && sz_timeline_len(tl) >= 3);
    assert(sz_timeline_drive_has(tl, 0, setup_name));
    sz_release(setup_name);
    sz_timeline_free(tl);
  }
  unsetenv("SCUZZ_UI_RUNTIME");
  {
    char spec[256];
    snprintf(spec, sizeof spec, "%s,%s", dump, dump);
    assert(sz_judge_rel_main(spec) == 0);
  }
  key = sz_string_from_cstr("Main:1:2:probe");
  sz_fuzz_hit(key);
  sz_release(key);
  {
    char line[64];
    FILE *c = fopen(cov, "r");
    assert(c && fgets(line, sizeof line, c));
    assert(strncmp(line, "Main:0:0:build", 14) == 0);
    assert(fgets(line, sizeof line, c));
    assert(strncmp(line, "Main:1:2:probe", 14) == 0);
    fclose(c);
  }
  /* No drive script: the probe runs `program` and fails with its message. */
  unsetenv("SCUZZ_EV_DRIVE_SCRIPT");
  unsetenv("SCUZZ_DRIVE_SCRIPT");
  {
    SzIo *boom = sz_io_fail_cstr("boom");
    r = sz_io_unsafe_run(sz_fuzz_probe(boom));
    assert(!r.ok);
    assert(strcmp(sz_string_cstr(r.error->message), "boom") == 0);
    sz_release(r.error);
    sz_release(boom);
  }
  r = sz_io_unsafe_run(sz_fuzz_setup(NULL));
  assert(r.ok);
  sz_release(ctx);
  unsetenv("SCUZZ_EV_TESTRT");
  unsetenv("SCUZZ_EV_TIMELINE_DUMP");
  unsetenv("SCUZZ_EV_COVERAGE_DUMP");
  unsetenv("SCUZZ_TESTRT");
  unsetenv("SCUZZ_TIMELINE_DUMP");
  unsetenv("SCUZZ_COVERAGE_DUMP");
  sz_testrt_oracles_refresh();
  sz_coverage_env_refresh();
  sz_property_session_reset();
  sz_testrt_reset();
  remove(dump);
  remove(cov);
  remove(script);
}

static void check_retry_after(const char *text, int64_t now, int64_t want) {
  SzString *value = sz_string_from_cstr(text);
  int64_t got = sz_net_retry_after_millis(value, now);
  if (got != want)
    fprintf(stderr, "retry-after %s: got %lld, want %lld\n", text,
            (long long)got, (long long)want);
  assert(got == want);
  sz_release(value);
}

static void test_retry_after(void) {
  int64_t epoch = 784111777000;
  const char *forms[] = {"Sun, 06 Nov 1994 08:49:37 GMT",
                         "Sunday, 06-Nov-94 08:49:37 GMT",
                         "Sun Nov  6 08:49:37 1994"};
  const char *bad[] = {"", "-1", "+1", "1.5", "1, 2", "1\n", "1\r",
    "Sun, 31 Nov 1994 08:49:37 GMT", "Mon, 06 Nov 1994 08:49:37 GMT",
    "Sun, 06 Nov 1994 24:49:37 GMT", "Sun, 06 Nov 1994 08:60:37 GMT",
    "Sun, 06 Nov 1994 08:49:60 GMT", "Sun, 06 Nov 1994 08:49:37 UTC",
    "Sun, 06 Nov 1994 08:49:37 GMT junk", "Sun, 06 nov 1994 08:49:37 GMT",
    "Thu, 29 Feb 1900 00:00:00 GMT", "Thu, 01 Jan 0000 00:00:00 GMT",
    "Sunday, 06-Nov-xx 08:49:37 GMT", "Sun Nov  x 08:49:37 1994"};
  size_t i;
  int64_t seconds;
  SzString *nul;
  for (i = 0; i < sizeof(forms) / sizeof(forms[0]); i++) {
    check_retry_after(forms[i], epoch - 1234, 1234);
    check_retry_after(forms[i], epoch, 0);
    check_retry_after(forms[i], epoch + 1, 0);
  }
  for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
    check_retry_after(bad[i], 0, -1);
  check_retry_after(" 001\t", INT64_MIN, 1000);
  check_retry_after("9223372036854775", 0, INT64_C(9223372036854775000));
  check_retry_after("9223372036854776", 0, -1);
  check_retry_after("999999999999999999999999999999999", 0, -1);
  check_retry_after(forms[0], INT64_MIN, -1);
  check_retry_after(forms[0], INT64_MAX, 0);
  check_retry_after("Tue, 29 Feb 2000 00:00:00 GMT", INT64_C(951782399000), 1000);
  check_retry_after("Sat, 31 Dec 2016 23:59:60 GMT", INT64_C(1483228799000), 1000);
  check_retry_after("Thursday, 01-Jan-70 00:00:00 GMT", 0, 0);
  check_retry_after("Mon, 01 Jan 0001 00:00:00 GMT", INT64_C(-62135596800001), 1);
  check_retry_after("Fri, 31 Dec 9999 23:59:59 GMT", INT64_C(253402300798000), 1000);
  check_retry_after("Wednesday, 01-Jan-70 00:00:00 GMT", INT64_C(1577836800000), INT64_C(1577923200000));
  check_retry_after("Thursday, 01-Jan-70 00:00:00 GMT", INT64_C(1577836799999), 0);
  for (seconds = INT64_C(-2208988800); seconds < INT64_C(4102444800); seconds += 1234567) {
    time_t instant = (time_t)seconds;
    struct tm tm;
    char text[64];
    assert(gmtime_r(&instant, &tm));
    assert(strftime(text, sizeof(text), "%a, %d %b %Y %H:%M:%S GMT", &tm));
    check_retry_after(text, seconds * 1000 - 1234, 1234);
  }
  nul = sz_string_from_bytes("1\0x", 3);
  assert(sz_net_retry_after_millis(nul, 0) == -1);
  sz_release(nul);
}

static int test_set_xattr(const char *path, const char *name, const char *val) {
#if defined(__APPLE__)
  return setxattr(path, name, val, strlen(val), 0, 0);
#else
  return setxattr(path, name, val, strlen(val), 0);
#endif
}

static ssize_t test_get_xattr(const char *path, const char *name, char *buf,
                               size_t len) {
#if defined(__APPLE__)
  return getxattr(path, name, buf, len, 0, 0);
#else
  return getxattr(path, name, buf, len);
#endif
}

static void test_atomic_fs_write(void) {
  char directory[] = "/tmp/scuzz_atomic_write.XXXXXX";
  char filename[256], alias[256], linkname[256], relname[256], midname[256];
  char chainname[256], dangname[256], loopname[256], dirlink[256], fifoname[256];
  SzString *path, *body, *fresh, *bad_path, *empty;
  SzIoResult result;
  struct stat st;
  struct timespec times[2];
  FILE *old_handle;
  char buf[32] = {0};
  char xbuf[16];
  pid_t child;
  int status;
  DIR *dir;
  struct dirent *entry;
  gid_t groups[64];
  gid_t keep_gid = (gid_t)-1;
  int ngroups;
  int gi;
  ssize_t xn;
  assert(mkdtemp(directory));
  snprintf(filename, sizeof(filename), "%s/report.txt", directory);
  snprintf(alias, sizeof(alias), "%s/alias.txt", directory);
  snprintf(linkname, sizeof(linkname), "%s/link.txt", directory);
  snprintf(relname, sizeof(relname), "%s/rel.txt", directory);
  snprintf(midname, sizeof(midname), "%s/mid.txt", directory);
  snprintf(chainname, sizeof(chainname), "%s/chain.txt", directory);
  snprintf(dangname, sizeof(dangname), "%s/dangling.txt", directory);
  snprintf(loopname, sizeof(loopname), "%s/loop.txt", directory);
  snprintf(dirlink, sizeof(dirlink), "%s/dirlink.txt", directory);
  snprintf(fifoname, sizeof(fifoname), "%s/pipe", directory);
  path = sz_string_from_cstr(filename);
  body = sz_string_from_cstr("prior report");
  fresh = sz_string_from_bytes("new\0report", 10);
  empty = sz_string_from_cstr("");
  sz_testrt_reset();
  assert(sz_io_unsafe_run(sz_fs_write(path, body)).ok);
  assert(stat(filename, &st) == 0 && (st.st_mode & 0777) == 0600);
  assert(chmod(filename, 0640) == 0);
  assert(link(filename, alias) == 0);
  old_handle = fopen(filename, "rb");
  assert(old_handle);
  assert(sz_io_unsafe_run(sz_fs_write(path, fresh)).ok);
  assert(fread(buf, 1, sizeof(buf), old_handle) == 12);
  assert(memcmp(buf, "prior report", 12) == 0);
  assert(fclose(old_handle) == 0);
  result = sz_io_unsafe_run(sz_fs_read(path));
  assert(result.ok && sz_string_len(result.value) == 10);
  assert(memcmp(sz_string_cstr(result.value), "new\0report", 10) == 0);
  sz_release(result.value);
  assert(stat(filename, &st) == 0 && (st.st_mode & 0777) == 0640);
  assert(test_set_xattr(filename, "user.scuzz", "keep") == 0);
  times[0].tv_sec = 1500000000;
  times[0].tv_nsec = 0;
  times[1].tv_sec = 1500000001;
  times[1].tv_nsec = 0;
  assert(utimensat(AT_FDCWD, filename, times, 0) == 0);
  ngroups = getgroups(64, groups);
  for (gi = 0; gi < ngroups; gi++) {
    if (groups[gi] != getegid()) {
      keep_gid = groups[gi];
      break;
    }
  }
  if (keep_gid != (gid_t)-1)
    assert(chown(filename, geteuid(), keep_gid) == 0);
  bad_path = sz_string_from_bytes(filename, strlen(filename) + 1);
  result = sz_io_unsafe_run(sz_fs_write(bad_path, body));
  assert(!result.ok);
  sz_release(result.error);
  sz_release(bad_path);
  bad_path = sz_string_from_cstr(directory);
  result = sz_io_unsafe_run(sz_fs_write(bad_path, body));
  assert(!result.ok);
  sz_release(result.error);
  sz_release(bad_path);
  assert(symlink(filename, linkname) == 0);
  bad_path = sz_string_from_cstr(linkname);
  result = sz_io_unsafe_run(sz_fs_write(bad_path, body));
  assert(result.ok);
  sz_release(bad_path);
  assert(lstat(linkname, &st) == 0 && S_ISLNK(st.st_mode));
  result = sz_io_unsafe_run(sz_fs_read(path));
  assert(result.ok && sz_string_len(result.value) == 12);
  assert(memcmp(sz_string_cstr(result.value), "prior report", 12) == 0);
  sz_release(result.value);
  assert(symlink("report.txt", relname) == 0);
  bad_path = sz_string_from_cstr(relname);
  result = sz_io_unsafe_run(sz_fs_write(bad_path, fresh));
  assert(result.ok);
  sz_release(bad_path);
  assert(lstat(relname, &st) == 0 && S_ISLNK(st.st_mode));
  result = sz_io_unsafe_run(sz_fs_read(path));
  assert(result.ok && sz_string_len(result.value) == 10);
  assert(memcmp(sz_string_cstr(result.value), "new\0report", 10) == 0);
  sz_release(result.value);
  assert(symlink(filename, midname) == 0);
  assert(symlink(midname, chainname) == 0);
  bad_path = sz_string_from_cstr(chainname);
  result = sz_io_unsafe_run(sz_fs_write(bad_path, body));
  assert(result.ok);
  sz_release(bad_path);
  assert(lstat(midname, &st) == 0 && S_ISLNK(st.st_mode));
  assert(lstat(chainname, &st) == 0 && S_ISLNK(st.st_mode));
  result = sz_io_unsafe_run(sz_fs_read(path));
  assert(result.ok && sz_string_len(result.value) == 12);
  assert(memcmp(sz_string_cstr(result.value), "prior report", 12) == 0);
  sz_release(result.value);
  assert(symlink("missing-target", dangname) == 0);
  bad_path = sz_string_from_cstr(dangname);
  result = sz_io_unsafe_run(sz_fs_write(bad_path, body));
  assert(!result.ok);
  sz_release(result.error);
  sz_release(bad_path);
  assert(lstat(dangname, &st) == 0 && S_ISLNK(st.st_mode));
  assert(symlink("loop.txt", loopname) == 0);
  bad_path = sz_string_from_cstr(loopname);
  result = sz_io_unsafe_run(sz_fs_write(bad_path, body));
  assert(!result.ok);
  sz_release(result.error);
  sz_release(bad_path);
  assert(lstat(loopname, &st) == 0 && S_ISLNK(st.st_mode));
  assert(symlink(directory, dirlink) == 0);
  bad_path = sz_string_from_cstr(dirlink);
  result = sz_io_unsafe_run(sz_fs_write(bad_path, body));
  assert(!result.ok);
  sz_release(result.error);
  sz_release(bad_path);
  assert(lstat(dirlink, &st) == 0 && S_ISLNK(st.st_mode));
  assert(mkfifo(fifoname, 0600) == 0);
  bad_path = sz_string_from_cstr(fifoname);
  result = sz_io_unsafe_run(sz_fs_write(bad_path, body));
  assert(!result.ok);
  sz_release(result.error);
  sz_release(bad_path);
  assert(lstat(fifoname, &st) == 0 && S_ISFIFO(st.st_mode));
  assert(stat(filename, &st) == 0);
  assert((st.st_mode & 0777) == 0640);
  assert(st.st_mtime != 1500000001);
  xn = test_get_xattr(filename, "user.scuzz", xbuf, sizeof xbuf);
  assert(xn == 4 && memcmp(xbuf, "keep", 4) == 0);
  if (keep_gid != (gid_t)-1)
    assert(st.st_gid == keep_gid);

  child = fork();
  assert(child >= 0);
  if (!child) {
    struct rlimit limit = {4, 4};
    assert(signal(SIGXFSZ, SIG_IGN) != SIG_ERR);
    assert(setrlimit(RLIMIT_FSIZE, &limit) == 0);
    result = sz_io_unsafe_run(sz_fs_write(path, body));
    assert(!result.ok);
    sz_release(result.error);
    _exit(0);
  }
  assert(waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  result = sz_io_unsafe_run(sz_fs_read(path));
  assert(result.ok && sz_string_len(result.value) == 12);
  assert(memcmp(sz_string_cstr(result.value), "prior report", 12) == 0);
  sz_release(result.value);
  dir = opendir(directory);
  assert(dir);
  while ((entry = readdir(dir)))
    assert(strncmp(entry->d_name, ".scuzz-write-", 13) != 0);
  closedir(dir);
  assert(sz_io_unsafe_run(sz_fs_write(path, empty)).ok);
  assert(stat(filename, &st) == 0 && st.st_size == 0);
  assert((st.st_mode & 0777) == 0640);
  assert(st.st_mtime != 1500000001);
  xn = test_get_xattr(filename, "user.scuzz", xbuf, sizeof xbuf);
  assert(xn == 4 && memcmp(xbuf, "keep", 4) == 0);
  if (keep_gid != (gid_t)-1)
    assert(st.st_gid == keep_gid);
  sz_release(path);
  sz_release(body);
  sz_release(fresh);
  sz_release(empty);
  assert(unlink(linkname) == 0);
  assert(unlink(relname) == 0);
  assert(unlink(midname) == 0);
  assert(unlink(chainname) == 0);
  assert(unlink(dangname) == 0);
  assert(unlink(loopname) == 0);
  assert(unlink(dirlink) == 0);
  assert(unlink(fifoname) == 0);
  assert(unlink(alias) == 0);
  assert(unlink(filename) == 0);
  assert(rmdir(directory) == 0);
}

static void test_file_timeline(void) {
  const char *dump_path = "/tmp/scuzz_test_file_timeline.dump";
  SzString *path = sz_string_from_cstr("report.txt");
  SzString *alias = sz_string_from_cstr("./report.txt");
  SzString *empty_path = sz_string_from_cstr("empty.txt");
  SzString *directory = sz_string_from_cstr("folder");
  SzString *nul_path = sz_string_from_bytes("report.txt\0other", 16);
  SzString *long_path = sz_string_from_cstr("report.txt.more");
  SzString *old = sz_string_from_bytes("old\n\0", 5);
  SzString *fresh = sz_string_from_cstr("new");
  SzString *empty = sz_string_from_cstr("");
  void *timeline;
  sz_testrt_reset();
  sz_testrt_install();
  setenv("SCUZZ_TESTRT", "1", 1);
  setenv("SCUZZ_TIMELINE_DUMP", dump_path, 1);
  sz_testrt_oracles_refresh();
  sz_property_session_reset();
  assert(sz_io_unsafe_run(sz_fs_write(path, old)).ok);
  assert(sz_io_unsafe_run(sz_fs_write(empty_path, empty)).ok);
  assert(sz_io_unsafe_run(sz_fs_mkdirs(directory)).ok);
  assert(sz_io_unsafe_run(sz_fs_write(long_path, old)).ok);
  sz_property_session_step();
  assert(sz_io_unsafe_run(sz_fs_write(path, fresh)).ok);
  assert(sz_io_unsafe_run(sz_fs_delete(empty_path)).ok);
  sz_property_session_step();
  assert(sz_io_unsafe_run(sz_fs_delete(path)).ok);
  sz_property_session_step();
  assert(sz_io_unsafe_run(sz_fs_write(path, old)).ok);
  assert(sz_io_unsafe_run(sz_fs_write(empty_path, empty)).ok);
  sz_property_session_step();
  sz_property_session_end();
  sz_property_session_reset();
  timeline = sz_timeline_load(dump_path);
  assert(timeline && sz_timeline_len(timeline) == 4);
  assert(sz_timeline_file_text_is(timeline, 0, path, old));
  assert(sz_timeline_file_text_is(timeline, 0, alias, old));
  assert(!sz_timeline_file_text_is(timeline, 1, path, old));
  assert(sz_timeline_file_text_is(timeline, 1, path, fresh));
  assert(!sz_timeline_file_text_is(timeline, 1, path, empty));
  assert(!sz_timeline_file_text_is(timeline, 2, path, fresh));
  assert(!sz_timeline_file_text_is(timeline, 2, path, empty));
  assert(sz_timeline_file_text_is(timeline, 0, empty_path, empty));
  assert(!sz_timeline_file_text_is(timeline, 1, empty_path, empty));
  assert(sz_timeline_file_same(timeline, 0, 3, path));
  assert(sz_timeline_file_same(timeline, 3, 0, alias));
  assert(sz_timeline_file_same(timeline, 0, 0, path));
  assert(!sz_timeline_file_same(timeline, 0, 1, path));
  assert(!sz_timeline_file_same(timeline, 1, 0, path));
  assert(!sz_timeline_file_same(timeline, 0, 2, path));
  assert(sz_timeline_file_same(timeline, 2, 2, path));
  assert(sz_timeline_file_same(timeline, 0, 3, empty_path));
  assert(sz_timeline_file_same(timeline, 1, 2, empty_path));
  assert(!sz_timeline_file_same(timeline, 0, 3, directory));
  assert(!sz_timeline_file_same(timeline, -1, 0, path));
  assert(!sz_timeline_file_same(timeline, 0, 4, path));
  assert(!sz_timeline_file_same(NULL, 0, 0, path));
  assert(!sz_timeline_file_same(timeline, 0, 0, NULL));
  assert(!sz_timeline_file_same(timeline, 0, 3, nul_path));
  sz_timeline_free(timeline);
  sz_release(directory);
  sz_release(nul_path);
  sz_release(long_path);
  sz_release(path);
  sz_release(alias);
  sz_release(empty_path);
  sz_release(old);
  sz_release(fresh);
  sz_release(empty);
  unsetenv("SCUZZ_TESTRT");
  unsetenv("SCUZZ_TIMELINE_DUMP");
  sz_testrt_oracles_refresh();
  sz_testrt_reset();
  remove(dump_path);
}

static void check_next_link(const char *base, const char *header, const char *expected) {
  SzString *b = sz_string_from_cstr(base), *h = sz_string_from_cstr(header);
  SzAdt *r = sz_net_next_link(b, h);
  assert(sz_adt_tag(r) == (expected ? 1 : 0));
  if (expected && strcmp(sz_string_cstr(sz_adt_payload(r)), expected)) {
    fprintf(stderr, "next Link %s: got %s, expected %s\n", header,
            sz_string_cstr(sz_adt_payload(r)), expected);
    assert(0);
  }
  sz_release(r); sz_release(b); sz_release(h);
}

static void check_string_bytes(const SzString *got, const char *want, size_t n) {
  assert(got && got->len == n);
  assert(memcmp(got->data, want, n) == 0);
}

static void check_encoding(SzString *(*encode)(const SzString *),
                           SzString *(*decode)(const SzString *),
                           const char *raw, size_t n, const char *text) {
  SzString *input = sz_string_from_bytes(raw, n);
  SzString *encoded = encode(input);
  SzString *decoded = decode(encoded);
  check_string_bytes(encoded, text, strlen(text));
  check_string_bytes(decoded, raw, n);
  sz_release(decoded);
  sz_release(encoded);
  sz_release(input);
}

static void test_encodings(void) {
  static const struct { const char *raw, *text; } base64[] = {
      {"", ""}, {"f", "Zg=="}, {"fo", "Zm8="}, {"foo", "Zm9v"},
      {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="}, {"foobar", "Zm9vYmFy"},
      {"abc", "YWJj"}};
  static const char *bad_hex[] = {"z0", "0z", "abc", " 0", "00 ", "0x00"};
  static const char *bad_base64[] = {
      "Y", "YQ", "YQ=", "!!!!", "=AAA", "A=AA", "AA=A", "====",
      "Zg==AAAA", "Zm8=AAAA", "Z g=", "Zg==\n", "____", "----"};
  static const struct { const char *raw, *digest; } sha256[] = {
      {"abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
      {"", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
      {"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
       "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"}};
  size_t base_bytes, base_count, live_bytes, live_count;
  unsigned char bytes[256];
  char hex[513];
  sz_alloc_stats(&base_bytes, &base_count);

  /* Fixed vectors check the encoded bytes independently of the decoder. */
  for (size_t i = 0; i < sizeof base64 / sizeof base64[0]; i++)
    check_encoding(sz_base64_encode, sz_base64_decode,
                   base64[i].raw, strlen(base64[i].raw), base64[i].text);
  check_encoding(sz_base64_encode, sz_base64_decode, "\0\xff", 2, "AP8=");
  check_encoding(sz_hex_encode, sz_hex_decode, "abc", 3, "616263");
  check_encoding(sz_hex_encode, sz_hex_decode, "", 0, "");
  check_encoding(sz_hex_encode, sz_hex_decode, "\0\xff", 2, "00ff");
  {
    SzString *input = sz_string_from_cstr("4D616E");
    SzString *decoded = sz_hex_decode(input);
    check_string_bytes(decoded, "Man", 3);
    sz_release(decoded);
    sz_release(input);
  }

  /* Each prefix checks binary bytes, embedded NUL, and all padding lengths. */
  for (size_t i = 0; i < sizeof bytes; i++) {
    bytes[i] = (unsigned char)i;
    snprintf(hex + i * 2, 3, "%02x", bytes[i]);
  }
  for (size_t n = 0; n <= sizeof bytes; n++) {
    SzString *input = sz_string_from_bytes((const char *)bytes, n);
    SzString *encoded = sz_hex_encode(input);
    SzString *decoded = sz_hex_decode(encoded);
    SzString *copy = sz_bytes_from_str(input);
    check_string_bytes(encoded, hex, n * 2);
    check_string_bytes(decoded, (const char *)bytes, n);
    check_string_bytes(copy, (const char *)bytes, n);
    assert(copy != input);
    sz_release(decoded);
    sz_release(encoded);
    encoded = sz_base64_encode(input);
    decoded = sz_base64_decode(encoded);
    assert(encoded->len == (n + 2) / 3 * 4);
    check_string_bytes(decoded, (const char *)bytes, n);
    sz_release(input);
    check_string_bytes(copy, (const char *)bytes, n);
    sz_release(copy);
    sz_release(decoded);
    sz_release(encoded);
  }

  for (int base64_mode = 0; base64_mode < 2; base64_mode++) {
    const char **invalid = base64_mode ? bad_base64 : bad_hex;
    size_t count = base64_mode ? sizeof bad_base64 / sizeof bad_base64[0]
                              : sizeof bad_hex / sizeof bad_hex[0];
    SzString *(*decode)(const SzString *) = base64_mode ? sz_base64_decode : sz_hex_decode;
    for (size_t i = 0; i < count; i++) {
      SzString *input = sz_string_from_cstr(invalid[i]);
      SzString *decoded = decode(input);
      check_string_bytes(decoded, "", 0);
      sz_release(decoded);
      sz_release(input);
    }
    {
      SzString *input = sz_string_from_bytes("00\0A", 4);
      SzString *decoded = decode(input);
      check_string_bytes(decoded, "", 0);
      sz_release(decoded);
      sz_release(input);
    }
  }
  for (size_t i = 0; i < sizeof sha256 / sizeof sha256[0]; i++) {
    SzString *input = sz_string_from_cstr(sha256[i].raw);
    SzString *digest = sz_hash_sha256(input);
    check_string_bytes(digest, sha256[i].digest, 64);
    sz_release(digest);
    sz_release(input);
  }
  sz_alloc_stats(&live_bytes, &live_count);
  assert(live_bytes == base_bytes && live_count == base_count);
}

static void test_hmac(void) {
  unsigned char key[255], body[1024], expected[32];
  const size_t keys[] = {0, 1, 20, 64, 65, 131, 255};
  const size_t sizes[] = {0, 1, 55, 56, 63, 64, 65, 128, 1024};
  char hex[65];
  size_t i, j, k;
  unsigned int olen;
  for (i = 0; i < sizeof key; i++) key[i] = (unsigned char)(i * 17);
  for (i = 0; i < sizeof body; i++) body[i] = (unsigned char)(i * 29);
  for (i = 0; i < sizeof keys / sizeof keys[0]; i++) {
    for (j = 0; j < sizeof sizes / sizeof sizes[0]; j++) {
      SzString *secret = sz_string_from_bytes((char *)key, keys[i]);
      SzString *message = sz_string_from_bytes((char *)body, sizes[j]);
      SzString *got = sz_hash_hmac_sha256(secret, message);
      assert(HMAC(EVP_sha256(), key, (int)keys[i], body, sizes[j], expected, &olen));
      assert(olen == 32);
      for (k = 0; k < 32; k++) snprintf(hex + 2 * k, 3, "%02x", expected[k]);
      assert(strcmp(sz_string_cstr(got), hex) == 0);
      assert(sz_hash_constant_time_equal(got, got));
      for (k = 0; k < 64; k++) {
        SzString *changed;
        hex[k] ^= 1;
        changed = sz_string_from_bytes(hex, 64);
        assert(!sz_hash_constant_time_equal(got, changed));
        sz_release(changed);
        hex[k] ^= 1;
      }
      sz_release(secret); sz_release(message); sz_release(got);
    }
  }
  {
    SzString *a = sz_string_from_bytes("a\0b", 3);
    SzString *b = sz_string_from_bytes("a\0c", 3);
    SzString *shorter = sz_string_from_cstr("a");
    SzString *empty = sz_string_from_cstr("");
    assert(!sz_hash_constant_time_equal(a, b));
    assert(!sz_hash_constant_time_equal(a, shorter));
    assert(sz_hash_constant_time_equal(empty, empty));
    sz_release(a); sz_release(b); sz_release(shorter); sz_release(empty);
  }
}

static void test_next_link(void) {
  const char *base = "https://api.test/a/b/c?old=1";
  static const struct { const char *ref, *path; } refs[] = {
    {"g", "/a/b/g"}, {"./g", "/a/b/g"}, {"g/", "/a/b/g/"},
    {"/g", "/g"}, {"//API.TEST:443/g", "/g"}, {"?y", "/a/b/c?y"},
    {"g?y", "/a/b/g?y"}, {"#s", "/a/b/c?old=1"}, {"", "/a/b/c?old=1"},
    {"g#s", "/a/b/g"}, {"g?y#s", "/a/b/g?y"}, {";x", "/a/b/;x"},
    {"g;x", "/a/b/g;x"}, {"g;x?y#s", "/a/b/g;x?y"},
    {".", "/a/b/"}, {"./", "/a/b/"}, {"..", "/a/"}, {"../", "/a/"},
    {"../g", "/a/g"}, {"../..", "/"}, {"../../", "/"}, {"../../g", "/g"},
    {"../../../g", "/g"}, {"/./g", "/g"}, {"/../g", "/g"},
    {"g/./h", "/a/b/g/h"}, {"g/../h", "/a/b/h"},
    {"g?y/./x", "/a/b/g?y/./x"}, {"g?y/../x", "/a/b/g?y/../x"},
    {"g//h", "/a/b/g//h"}, {"%2e%2e/g", "/a/b/%2e%2e/g"},
    {"?cursor=a%2Fb,c", "/a/b/c?cursor=a%2Fb,c"}
  };
  char header[2048], expected[2048];
  size_t i;
  for (i = 0; i < sizeof refs / sizeof refs[0]; i++) {
    snprintf(header, sizeof header, "<%s>; rel=next", refs[i].ref);
    snprintf(expected, sizeof expected, "https://api.test%s", refs[i].path);
    check_next_link(base, header, expected);
  }
  check_next_link(base, "</last>; rel=last, </next>; title=\"a, \\\"b\\\"\"; REL=\"prev NEXT\"", "https://api.test/next");
  check_next_link(base, "</next>; rel=prev; rel=next", "");
  check_next_link(base, "</next>; rel=next; anchor=\"#elsewhere\"", "");
  check_next_link(base, "</next>; rel=next, </other>; rel=next", NULL);
  check_next_link(base, "<https://evil.test/>; rel=next", NULL);
  check_next_link(base, "<http://api.test/>; rel=next", NULL);
  check_next_link(base, "<https://api.test:444/>; rel=next", NULL);
  check_next_link(base, "<https://user@api.test/>; rel=next", NULL);
  check_next_link(base, "<https://api.test:443/a/../next>; rel=next", "https://api.test/next");
  check_next_link(base, "</next>; rel=\"next", NULL);
  check_next_link(base, "</next; rel=next", NULL);
  check_next_link(base, "</next>; rel=next junk", NULL);
  check_next_link(base, "</next>; rel=next\r\n", NULL);
  check_next_link(base, " \t, ,", "");
  check_next_link("invalid", "", NULL);
  check_next_link(base, "<HTTPS://API.TEST/b>; rel=next", "https://api.test/b");
  check_next_link(base, "</bad%xy>; rel=next", NULL);
  check_next_link(base, "</bad%>; rel=next", NULL);
  check_next_link("https://[::1]:443/a", "<https://[0:0:0:0:0:0:0:1]/b>; rel=next", "https://[::1]:443/b");
}

static void test_http_long_target(void) {
  char host[256];
  char path[SZ_NET_HTTP_TARGET_CAP];
  char url[SZ_NET_HTTP_TARGET_CAP + 64];
  int port = 0, v6 = 0, tls = 0;
  const char *head = "https://cdn.example/file?";
  size_t head_len = strlen(head);
  size_t i;
  size_t query = 1100;
  memcpy(url, head, head_len);
  for (i = 0; i < query; i++)
    url[head_len + i] = 'A';
  url[head_len + query] = '\0';
  assert(sz_net_parse_http_url(url, host, sizeof host, path, sizeof path, &port, &v6, &tls) == 1);
  assert(strcmp(host, "cdn.example") == 0);
  assert(strlen(path) == strlen("/file?") + query);
  assert(port == 443 && tls == 1 && v6 == 0);
  assert(sz_net_parse_http_url(url, host, sizeof host, path, 1024, &port, &v6, &tls) == 0);
  query = SZ_NET_HTTP_TARGET_CAP - 1 - strlen("/file?");
  memcpy(url, head, head_len);
  for (i = 0; i < query; i++)
    url[head_len + i] = 'B';
  url[head_len + query] = '\0';
  assert(sz_net_parse_http_url(url, host, sizeof host, path, sizeof path, &port, &v6, &tls) == 1);
  assert(strlen(path) == SZ_NET_HTTP_TARGET_CAP - 1);
  url[head_len + query] = 'C';
  url[head_len + query + 1] = '\0';
  assert(sz_net_parse_http_url(url, host, sizeof host, path, sizeof path, &port, &v6, &tls) == 0);
}

static void test_http_url(void) {
  static const struct {
    const char *url, *host, *path;
    int port, v6, tls;
  } valid[] = {
    {"http://localhost", "localhost", "/", 80, 0, 0},
    {"https://localhost?cursor=a%2Fb#page", "localhost", "/?cursor=a%2Fb", 443, 0, 1},
    {"http://localhost:81?", "localhost", "/?", 81, 0, 0},
    {"http://localhost#?ignored", "localhost", "/", 80, 0, 0},
    {"http://localhost/a%23b?q=%20#ignored", "localhost", "/a%23b?q=%20", 80, 0, 0},
    {"https://[::1]:8443?cursor=2#page", "::1", "/?cursor=2", 8443, 1, 1},
    {"http://[::1]#page", "::1", "/", 80, 1, 0},
    {"http://localhost:65535/a//b?x=1&x=2", "localhost", "/a//b?x=1&x=2", 65535, 0, 0},
  };
  static const char *invalid[] = {
    "http://?x", "http://:80/x", "http://user@localhost/x",
    "http://[localhost]/x", "http://[::1]extra/x", "http://[::1/x",
    "http://localhost:0?x", "http://localhost:65536?x",
    "http://localhost:12345678901234567890/x", "http://localhost:80x/x",
    "http://localhost/a b", "http://localhost/\t", "http://localhost/\r\n",
    "http://localhost/\177", "ftp://localhost/x"
  };
  char host[256], path[128], sim_path[128];
  int port, v6, tls;
  int64_t sim_port;
  size_t i;
  for (i = 0; i < sizeof valid / sizeof valid[0]; i++) {
    assert(sz_net_parse_http_url(valid[i].url, host, sizeof host, path,
                                 sizeof path, &port, &v6, &tls) == 1);
    assert(strcmp(host, valid[i].host) == 0);
    assert(strcmp(path, valid[i].path) == 0);
    assert(port == valid[i].port && v6 == valid[i].v6 && tls == valid[i].tls);
    assert(sz_testrt_net_parse_loopback(valid[i].url, &sim_port, sim_path,
                                       sizeof sim_path) == 1);
    assert(sim_port == port && strcmp(sim_path, path) == 0);
    assert(sz_net_parse_http_url(valid[i].url, host, strlen(valid[i].host),
                                 path, sizeof path, &port, &v6, &tls) == 0);
    assert(sz_net_parse_http_url(valid[i].url, host, sizeof host, path,
                                 strlen(valid[i].path), &port, &v6, &tls) == 0);
    assert(sz_net_parse_http_url(valid[i].url, host, strlen(valid[i].host) + 1,
                                 path, strlen(valid[i].path) + 1,
                                 &port, &v6, &tls) == 1);
  }
  for (i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
    assert(sz_net_parse_http_url(invalid[i], host, sizeof host, path,
                                 sizeof path, &port, &v6, &tls) != 1);
    assert(sz_testrt_net_parse_loopback(invalid[i], &sim_port, sim_path,
                                       sizeof sim_path) == 0);
  }
  for (int mode = 0; mode < 2; mode++) {
    const char bad[] = "http://localhost/\0hidden";
    SzString *url = sz_string_from_bytes(bad, sizeof bad - 1);
    SzIoResult r;
    if (mode == 0) sz_testrt_install(); else sz_testrt_reset();
    r = sz_io_unsafe_run(sz_net_http_get(url, NULL));
    assert(!r.ok);
    assert(strstr(sz_string_cstr(r.error->message), "invalid URL"));
    sz_release(r.error);
    sz_release(url);
  }

}

static SzIo *live_ok(void *req, void *env) {
  SzString *body = sz_string_from_cstr("pong");
  void *resp;
  (void)req;
  (void)env;
  resp = sz_net_http_resp(200, NULL, body);
  sz_release(body);
  return pure_drop(resp);
}

static void test_live_replay(void) {
  SzString *url = sz_string_from_cstr("https://127.0.0.1:18087/records");
  SzString *far = sz_string_from_cstr("https://example.test/records");
  SzIoResult r;
  setenv("SCUZZ_TESTRT", "1", 1);
  setenv("SCUZZ_NET_LIVE", "1", 1);
  sz_testrt_install();
  r = sz_io_unsafe_run(both_drop(sz_net_serve_once_tls(18087, live_ok, NULL),
                                 sz_net_http_get(url, NULL)));
  if (!r.ok) {
    fprintf(stderr, "live replay: %s\n",
            r.error ? sz_string_cstr(r.error->message) : "fail");
    assert(r.ok);
  }
  assert(http_resp_status(((SzPair *)r.value)->right) == 200);
  sz_release(r.value);
  r = sz_io_unsafe_run(sz_net_http_get(far, NULL));
  assert(!r.ok);
  assert(strstr(sz_string_cstr(r.error->message), "non-loopback"));
  sz_release(r.error);
  sz_release(url);
  sz_release(far);
  unsetenv("SCUZZ_NET_LIVE");
  unsetenv("SCUZZ_TESTRT");
  sz_testrt_reset();
}

static void test_float_box_equality(void) {
  double nan = NAN;
  double pos = 0.0;
  double neg = -0.0;
  int64_t nan_bits, pos_bits, neg_bits;
  void *nan_box, *pos_box, *neg_box, *int_box;
  SzList *xs;
  memcpy(&nan_bits, &nan, sizeof(nan_bits));
  memcpy(&pos_bits, &pos, sizeof(pos_bits));
  memcpy(&neg_bits, &neg, sizeof(neg_bits));
  nan_box = sz_box_float_bits(nan_bits);
  pos_box = sz_box_float_bits(pos_bits);
  neg_box = sz_box_float_bits(neg_bits);
  int_box = sz_box_i64(pos_bits);
  assert(!sz_ptr_eq(nan_box, nan_box));
  void *containers[] = {
    sz_adt_new(7, nan_box), sz_pair_new(nan_box, nan_box),
    sz_list_cons(nan_box, NULL), sz_either_right(nan_box), sz_error_value(nan_box),
    sz_map_set(sz_map_empty(), int_box, nan_box, 0)
  };
  for (size_t i = 0; i < sizeof containers / sizeof containers[0]; i++) {
    assert(!sz_ptr_eq(containers[i], containers[i]));
    sz_release(containers[i]);
  }
  assert(sz_ptr_eq(pos_box, neg_box));
  assert(!sz_ptr_eq(pos_box, int_box));
  xs = sz_list_cons(neg_box, sz_list_nil());
  assert(sz_list_contains(xs, pos_box));
  assert(!sz_list_contains(xs, nan_box));
  sz_release(xs);
  sz_release(nan_box);
  sz_release(pos_box);
  sz_release(neg_box);
  sz_release(int_box);
}

typedef struct {
  const char *root;
  pthread_mutex_t lock;
  int stop;
} WalkChurnCtx;

static void *walk_churn_worker(void *arg) {
  WalkChurnCtx *ctx = (WalkChurnCtx *)arg;
  char sub_a[320], sub_b[320];
  snprintf(sub_a, sizeof sub_a, "%s/stage", ctx->root);
  snprintf(sub_b, sizeof sub_b, "%s/ready", ctx->root);
  for (;;) {
    int done;
    pthread_mutex_lock(&ctx->lock);
    done = ctx->stop;
    pthread_mutex_unlock(&ctx->lock);
    if (done)
      break;
    (void)mkdir(sub_a, 0700);
    (void)rename(sub_a, sub_b);
    (void)rmdir(sub_b);
    (void)rmdir(sub_a);
  }
  return NULL;
}

static void test_concurrent_fs_walk(void) {
  char directory[] = "/tmp/scuzz_walk_churn.XXXXXX";
  WalkChurnCtx ctx;
  pthread_t worker;
  int i;
  assert(mkdtemp(directory));
  ctx.root = directory;
  pthread_mutex_init(&ctx.lock, NULL);
  ctx.stop = 0;
  assert(pthread_create(&worker, NULL, walk_churn_worker, &ctx) == 0);
  for (i = 0; i < 64; i++) {
    SzString *path = sz_string_from_cstr(directory);
    SzIoResult r = sz_io_unsafe_run(sz_fs_walk(path));
    sz_release(path);
    assert(r.ok);
    sz_release(r.value);
  }
  pthread_mutex_lock(&ctx.lock);
  ctx.stop = 1;
  pthread_mutex_unlock(&ctx.lock);
  assert(pthread_join(worker, NULL) == 0);
  pthread_mutex_destroy(&ctx.lock);
  {
    SzString *path = sz_string_from_cstr(directory);
    SzIoResult r = sz_io_unsafe_run(sz_fs_delete(path));
    sz_release(path);
    assert(r.ok);
  }
}

int main(void) {
  test_float_box_equality();
  test_hmac();
  test_next_link();
  test_http_url();
  test_http_long_target();
  test_retry_after();
  test_atomic_fs_write();
  test_concurrent_fs_walk();
  test_request_headers();
  test_live_replay();
  /* List.head_opt: None on empty, Some payload on a cell. C List.head still panics. */
  {
    SzList *xs;
    void *box;
    SzAdt *none;
    SzAdt *some;
    none = (SzAdt *)sz_list_head_opt(sz_list_nil());
    assert(none);
    assert(sz_adt_tag(none) == 0);
    assert(sz_adt_payload(none) == NULL);
    sz_release(none);
    box = sz_box_i64(7);
    xs = sz_list_cons(box, sz_list_nil());
    sz_release(box);
    some = (SzAdt *)sz_list_head_opt(xs);
    assert(some);
    assert(sz_adt_tag(some) == 1);
    assert(sz_unbox_i64(sz_adt_payload(some)) == 7);
    sz_release(some);
    sz_release(xs);
  }

  /* delay */
  delay_calls = 0;
  SzIo *d = sz_io_delay(delay_inc, NULL);
  SzIoResult r = sz_io_unsafe_run(d);
  assert(r.ok);
  assert((intptr_t)r.value == 42);
  assert(delay_calls == 1);

  /* Peak tracks high-water live bytes; reset keeps live and lowers peak. */
  {
    size_t live_bytes = 0, live_count = 0;
    size_t peak0, peak1;
    void *p;
    sz_alloc_stats(&live_bytes, &live_count);
    sz_alloc_reset_stats();
    peak0 = sz_alloc_peak_bytes();
    assert(peak0 == live_bytes);
    p = sz_alloc(4096);
    peak1 = sz_alloc_peak_bytes();
    assert(peak1 >= peak0 + 4096);
    sz_free(p);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(sz_alloc_peak_bytes() == peak1);
    sz_alloc_reset_stats();
    assert(sz_alloc_peak_bytes() == live_bytes);
  }

  /* Heap census tracks RC kinds and dump delta. */
  {
    size_t kb0 = 0, kc0 = 0, kb1 = 0, kc1 = 0;
    size_t live_bytes = 0, live_count = 0;
    int64_t db = 0, dc = 0;
    char heap[1536];
    void *raw;
    SzString *s;
    SzList *xs;
    void *box;
    SzMap *m;
    SzIo *io;
    SzStream *st;
    SzError *err;
    SzRef *ref;
    SzQueue *q;
    SzDeferred *d;
    SzEither *ei;
    SzPair *pair;
    SzAdt *adt;
    SzLangResource *lr;
    int i;

    assert(strcmp(sz_alloc_kind_name(SZ_RC_RAW), "raw") == 0);
    assert(strcmp(sz_alloc_kind_name(SZ_RC_STRING), "string") == 0);
    assert(strcmp(sz_alloc_kind_name(SZ_RC_PAIR), "pair") == 0);
    assert(strcmp(sz_alloc_kind_name(99), "raw") == 0);

    sz_alloc_kind_stats(SZ_RC_RAW, &kb0, &kc0);
    sz_alloc_mark();
    raw = sz_alloc(64);
    sz_alloc_kind_stats(SZ_RC_RAW, &kb1, &kc1);
    assert(kc1 == kc0 + 1);
    assert(kb1 >= kb0 + 64);
    sz_alloc_delta(&db, &dc);
    assert(dc == 1);
    assert(db >= 64);
    sz_alloc_format_heap(heap, sizeof heap, 0);
    assert(strstr(heap, "live_bytes=") != NULL);
    assert(strstr(heap, "delta_count=1") != NULL);
    assert(strstr(heap, "delta_bytes=") != NULL);
    for (i = 0; i < SZ_RC_KIND_COUNT; i++) {
      char line[64];
      snprintf(line, sizeof line, "%s=", sz_alloc_kind_name((uint32_t)i));
      assert(strstr(heap, line) != NULL);
    }
    sz_alloc_format_heap(heap, sizeof heap, 1);
    sz_free(raw);
    sz_alloc_delta(&db, &dc);
    assert(dc == -1);
    sz_alloc_format_heap(heap, sizeof heap, 0);
    assert(strstr(heap, "delta_count=-1") != NULL);

    sz_alloc_kind_stats(SZ_RC_STRING, &kb0, &kc0);
    sz_alloc_stats(&live_bytes, &live_count);
    s = sz_string_from_cstr("census");
    sz_alloc_kind_stats(SZ_RC_STRING, &kb1, &kc1);
    assert(kc1 == kc0 + 1);
    sz_release(s);
    sz_alloc_kind_stats(SZ_RC_STRING, &kb1, &kc1);
    assert(kc1 == kc0);
    sz_alloc_stats(&kb1, &kc1);
    assert(kc1 == live_count);
    assert(kb1 == live_bytes);

    sz_alloc_kind_stats(SZ_RC_LIST, &kb0, &kc0);
    sz_alloc_kind_stats(SZ_RC_STRING, &kb1, &kc1);
    s = sz_string_from_cstr("h");
    xs = sz_list_cons(s, NULL);
    sz_release(s);
    sz_alloc_kind_stats(SZ_RC_LIST, &live_bytes, &live_count);
    assert(live_count == kc0 + 1);
    sz_alloc_kind_stats(SZ_RC_STRING, &live_bytes, &live_count);
    assert(live_count == kc1 + 1);
    sz_release(xs);
    sz_alloc_kind_stats(SZ_RC_LIST, &live_bytes, &live_count);
    assert(live_count == kc0);
    sz_alloc_kind_stats(SZ_RC_STRING, &live_bytes, &live_count);
    assert(live_count == kc1);

    sz_alloc_kind_stats(SZ_RC_BOX, &kb0, &kc0);
    box = sz_box_i64(7);
    sz_alloc_kind_stats(SZ_RC_BOX, &kb1, &kc1);
    assert(kc1 == kc0 + 1);
    sz_release(box);
    sz_alloc_kind_stats(SZ_RC_BOX, &kb1, &kc1);
    assert(kc1 == kc0);

    sz_alloc_kind_stats(SZ_RC_MAP, &kb0, &kc0);
    s = sz_string_from_cstr("k");
    box = sz_box_i64(1);
    m = sz_map_set(NULL, s, box, 1);
    sz_release(s);
    sz_release(box);
    sz_alloc_kind_stats(SZ_RC_MAP, &kb1, &kc1);
    assert(kc1 == kc0 + 1);
    sz_release(m);
    sz_alloc_kind_stats(SZ_RC_MAP, &kb1, &kc1);
    assert(kc1 == kc0);

    sz_alloc_kind_stats(SZ_RC_IO, &kb0, &kc0);
    io = sz_io_pure(NULL);
    sz_alloc_kind_stats(SZ_RC_IO, &kb1, &kc1);
    assert(kc1 == kc0 + 1);
    sz_release(io);
    sz_alloc_kind_stats(SZ_RC_IO, &kb1, &kc1);
    assert(kc1 == kc0);

    sz_alloc_kind_stats(SZ_RC_STREAM, &kb0, &kc0);
    s = sz_string_from_cstr("e");
    st = sz_stream_emit(s);
    sz_release(s);
    sz_alloc_kind_stats(SZ_RC_STREAM, &kb1, &kc1);
    assert(kc1 == kc0 + 2);
    sz_release(st);
    sz_alloc_kind_stats(SZ_RC_STREAM, &kb1, &kc1);
    assert(kc1 == kc0);

    sz_alloc_kind_stats(SZ_RC_ERROR, &kb0, &kc0);
    err = sz_error_new(1, "boom");
    sz_alloc_kind_stats(SZ_RC_ERROR, &kb1, &kc1);
    assert(kc1 == kc0 + 1);
    sz_release(err);
    sz_alloc_kind_stats(SZ_RC_ERROR, &kb1, &kc1);
    assert(kc1 == kc0);

    sz_alloc_kind_stats(SZ_RC_REF, &kb0, &kc0);
    s = sz_string_from_cstr("r");
    ref = sz_ref_make(s);
    sz_release(s);
    sz_alloc_kind_stats(SZ_RC_REF, &kb1, &kc1);
    assert(kc1 == kc0 + 1);
    sz_release(ref);
    sz_alloc_kind_stats(SZ_RC_REF, &kb1, &kc1);
    assert(kc1 == kc0);

    sz_alloc_kind_stats(SZ_RC_QUEUE, &kb0, &kc0);
    q = sz_queue_make();
    sz_alloc_kind_stats(SZ_RC_QUEUE, &kb1, &kc1);
    assert(kc1 == kc0 + 1);
    sz_release(q);
    sz_alloc_kind_stats(SZ_RC_QUEUE, &kb1, &kc1);
    assert(kc1 == kc0);

    sz_alloc_kind_stats(SZ_RC_DEFERRED, &kb0, &kc0);
    d = sz_deferred_make();
    sz_alloc_kind_stats(SZ_RC_DEFERRED, &kb1, &kc1);
    assert(kc1 == kc0 + 1);
    sz_release(d);
    sz_alloc_kind_stats(SZ_RC_DEFERRED, &kb1, &kc1);
    assert(kc1 == kc0);

    sz_alloc_kind_stats(SZ_RC_EITHER, &kb0, &kc0);
    s = sz_string_from_cstr("ok");
    ei = sz_either_right(s);
    sz_release(s);
    sz_alloc_kind_stats(SZ_RC_EITHER, &kb1, &kc1);
    assert(kc1 == kc0 + 1);
    sz_release(ei);
    sz_alloc_kind_stats(SZ_RC_EITHER, &kb1, &kc1);
    assert(kc1 == kc0);

    sz_alloc_kind_stats(SZ_RC_PAIR, &kb0, &kc0);
    s = sz_string_from_cstr("l");
    box = sz_box_i64(2);
    pair = sz_pair_new(s, box);
    sz_release(s);
    sz_release(box);
    sz_alloc_kind_stats(SZ_RC_PAIR, &kb1, &kc1);
    assert(kc1 == kc0 + 1);
    sz_release(pair);
    sz_alloc_kind_stats(SZ_RC_PAIR, &kb1, &kc1);
    assert(kc1 == kc0);

    sz_alloc_kind_stats(SZ_RC_ADT, &kb0, &kc0);
    s = sz_string_from_cstr("p");
    adt = sz_adt_new(1, s);
    sz_release(s);
    sz_alloc_kind_stats(SZ_RC_ADT, &kb1, &kc1);
    assert(kc1 == kc0 + 1);
    sz_release(adt);
    sz_alloc_kind_stats(SZ_RC_ADT, &kb1, &kc1);
    assert(kc1 == kc0);

    sz_alloc_kind_stats(SZ_RC_RESOURCE, &kb0, &kc0);
    io = pure_drop(sz_string_from_cstr("a"));
    lr = sz_lang_resource_make(io, lang_release, NULL);
    sz_release(io);
    sz_alloc_kind_stats(SZ_RC_RESOURCE, &kb1, &kc1);
    assert(kc1 == kc0 + 1);
    sz_release(lr);
    sz_alloc_kind_stats(SZ_RC_RESOURCE, &kb1, &kc1);
    assert(kc1 == kc0);
  }

  /* Live list walks remaining blocks; panic dumps them and sweeps. */
  {
    size_t live_bytes = 0, live_count = 0;
    size_t kb0 = 0, kc0 = 0, kb1 = 0, kc1 = 0;
    LiveVisit before, after;
    char live[2048];
    char panic[4096];
    void *raw;
    SzString *s;
    SzList *xs;
    void *box;
    SzMap *m;
    SzError *err;
    SzAdt *adt;
    int i;
    pid_t pid;
    int fds[2];
    char child_err[8192];
    const char *panic_path = "/tmp/scuzz_panic.dump";
    char *dumped;

    assert(sz_alloc_format_live(NULL, 16, 4) == 0);
    assert(sz_alloc_format_live(live, 0, 4) == 0);
    assert(sz_alloc_format_panic(NULL, 16, "x") == 0);
    assert(sz_alloc_format_panic(live, 0, "x") == 0);
    sz_alloc_walk(NULL, NULL);
    sz_alloc_set_panic_dump(NULL);
    sz_alloc_set_panic_dump("");
    assert(sz_alloc_panic_dump_path() == NULL);
    sz_alloc_set_panic_dump("/tmp/scuzz_panic_path.dump");
    assert(strcmp(sz_alloc_panic_dump_path(), "/tmp/scuzz_panic_path.dump") == 0);
    sz_alloc_set_panic_dump(NULL);
    assert(sz_alloc_panic_dump_path() == NULL);

    memset(&before, 0, sizeof before);
    sz_alloc_walk(live_visit_acc, &before);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(before.n == (int)live_count);
    assert(before.bytes == live_bytes);

    sz_alloc_kind_stats(SZ_RC_STRING, &kb0, &kc0);
    s = sz_string_from_cstr("live-row");
    xs = sz_list_cons(s, NULL);
    sz_release(s);
    raw = sz_alloc(48);
    box = sz_box_i64(9);
    {
      SzString *key = sz_string_from_cstr("k");
      SzString *payload = sz_string_from_cstr("p");
      m = sz_map_set(NULL, key, box, 1);
      sz_release(key);
      adt = sz_adt_new(3, payload);
      sz_release(payload);
    }
    sz_release(box);
    err = sz_error_new(2, "e");

    memset(&after, 0, sizeof after);
    sz_alloc_walk(live_visit_acc, &after);
    assert(after.n > before.n);
    assert(after.strings > before.strings);
    assert(after.lists == before.lists + 1);
    assert(after.raw >= before.raw + 1);
    assert(after.boxes >= before.boxes + 1);
    assert(after.maps == before.maps + 1);

    sz_alloc_format_live(live, sizeof live, -1);
    assert(strstr(live, "string rc=") != NULL);
    assert(strstr(live, "list rc=") != NULL);
    assert(strstr(live, "raw rc=0 bytes=") != NULL);
    assert(strstr(live, "box rc=") != NULL);
    assert(strstr(live, "map rc=") != NULL);
    assert(strstr(live, "error rc=") != NULL);
    assert(strstr(live, "adt rc=") != NULL);
    assert(strstr(live, "truncated=") == NULL);

    sz_alloc_format_live(live, sizeof live, 1);
    assert(strstr(live, "truncated=") != NULL);

    sz_alloc_format_live(live, sizeof live, 0);
    assert(strstr(live, "truncated=") != NULL);
    assert(strstr(live, "string rc=") == NULL);

    sz_alloc_format_panic(panic, sizeof panic, "probe");
    assert(strstr(panic, "scuzz panic: probe") != NULL);
    sz_panic_push_src("Main.scuzz:2:14");
    sz_alloc_format_panic(panic, sizeof panic, "probe");
    assert(strstr(panic, "scuzz panic: Main.scuzz:2:14: probe") != NULL);
    sz_panic_pop_src();
    sz_alloc_format_panic(panic, sizeof panic, "probe");
    assert(strstr(panic, "scuzz panic: probe") != NULL);
    assert(strstr(panic, "Main.scuzz:2:14") == NULL);
    for (int depth = 0; depth < 1024; depth++)
      sz_panic_push_src("Outer.scuzz:1:1");
    sz_panic_push_src("Inner.scuzz:2:2");
    sz_panic_push_src("Deep.scuzz:3:3");
    sz_alloc_format_panic(panic, sizeof panic, "probe");
    assert(strstr(panic, "scuzz panic: Deep.scuzz:3:3: probe") != NULL);
    sz_panic_pop_src();
    sz_alloc_format_panic(panic, sizeof panic, "probe");
    assert(strstr(panic, "scuzz panic: Inner.scuzz:2:2: probe") != NULL);
    sz_panic_pop_src();
    sz_alloc_format_panic(panic, sizeof panic, "probe");
    assert(strstr(panic, "scuzz panic: Outer.scuzz:1:1: probe") != NULL);
    for (int depth = 0; depth < 1024; depth++)
      sz_panic_pop_src();
    sz_panic_push_src("Outer.scuzz:1:1");
    sz_panic_push_src(NULL);
    sz_alloc_format_panic(panic, sizeof panic, "probe");
    assert(strstr(panic, "scuzz panic: Outer.scuzz:1:1: probe") != NULL);
    sz_panic_pop_src();
    sz_panic_pop_src();
    sz_alloc_format_panic(panic, sizeof panic, "probe");
    assert(strstr(panic, "scuzz panic: probe") != NULL);
    assert(strstr(panic, "[heap]") != NULL);
    assert(strstr(panic, "live_bytes=") != NULL);
    assert(strstr(panic, "[live]") != NULL);
    assert(strstr(panic, "string rc=") != NULL);
    sz_alloc_format_panic(panic, sizeof panic, NULL);
    assert(strstr(panic, "scuzz panic: (null)") != NULL);

    sz_free(raw);
    sz_release(xs);
    sz_release(m);
    sz_release(err);
    sz_release(adt);
    sz_alloc_kind_stats(SZ_RC_STRING, &kb1, &kc1);
    assert(kc1 == kc0);

    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      s = sz_string_from_cstr("sweep-child");
      xs = sz_list_cons(s, NULL);
      sz_release(s);
      raw = sz_alloc(32);
      (void)raw;
      (void)xs;
      sz_alloc_sweep();
      sz_alloc_stats(&live_bytes, &live_count);
      _exit(live_count == 0 && live_bytes == 0 ? 0 : 1);
    }
    {
      int st = 0;
      assert(waitpid(pid, &st, 0) == pid);
      assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }

    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      sz_alloc_sweep();
      sz_alloc_sweep();
      sz_alloc_stats(&live_bytes, &live_count);
      _exit(live_count == 0 ? 0 : 1);
    }
    {
      int st = 0;
      assert(waitpid(pid, &st, 0) == pid);
      assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }

    assert(pipe(fds) == 0);
    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      dup2(fds[1], STDERR_FILENO);
      close(fds[0]);
      close(fds[1]);
      s = sz_string_from_cstr("panic-live");
      (void)s;
      sz_panic("boom");
    }
    close(fds[1]);
    read_fd_all(fds[0], child_err, sizeof child_err);
    close(fds[0]);
    assert(wait_aborted(pid));
    assert(strstr(child_err, "scuzz panic: boom") != NULL);
    assert(strstr(child_err, "[heap]") != NULL);
    assert(strstr(child_err, "[live]") != NULL);
    assert(strstr(child_err, "string rc=") != NULL);

    remove(panic_path);
    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      if (!freopen("/dev/null", "w", stderr))
        _exit(2);
      sz_alloc_set_panic_dump(panic_path);
      s = sz_string_from_cstr("file-live");
      xs = sz_list_cons(s, NULL);
      sz_release(s);
      (void)xs;
      sz_panic("file boom");
    }
    assert(wait_aborted(pid));
    dumped = slurp_path(panic_path);
    assert(dumped);
    assert(strstr(dumped, "scuzz panic: file boom") != NULL);
    assert(strstr(dumped, "[heap]") != NULL);
    assert(strstr(dumped, "[live]") != NULL);
    assert(strstr(dumped, "list rc=") != NULL);
    free(dumped);
    remove(panic_path);

    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      if (!freopen("/dev/null", "w", stderr))
        _exit(2);
      setenv("SCUZZ_PANIC_DUMP", panic_path, 1);
      sz_alloc_set_panic_dump(NULL);
      sz_panic("env boom");
    }
    assert(wait_aborted(pid));
    dumped = slurp_path(panic_path);
    assert(dumped);
    assert(strstr(dumped, "scuzz panic: env boom") != NULL);
    assert(strstr(dumped, "[live]") != NULL);
    free(dumped);
    remove(panic_path);

    /* Nested RC graph still sweeps to zero. */
    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      SzString *a = sz_string_from_cstr("a");
      SzString *b = sz_string_from_cstr("b");
      SzList *tail = sz_list_cons(b, NULL);
      SzList *head = sz_list_cons(a, tail);
      SzMap *mm;
      SzEither *ei;
      SzPair *pair;
      SzRef *ref;
      SzQueue *q;
      SzDeferred *d;
      SzIo *io;
      sz_release(a);
      sz_release(b);
      sz_release(tail);
      mm = sz_map_set(NULL, sz_string_from_cstr("mk"), sz_box_i64(1), 1);
      ei = sz_either_right(sz_string_from_cstr("ok"));
      pair = sz_pair_new(sz_string_from_cstr("l"), sz_box_i64(2));
      ref = sz_ref_make(sz_string_from_cstr("r"));
      q = sz_queue_make();
      d = sz_deferred_make();
      io = sz_io_pure(sz_string_from_cstr("io"));
      (void)head;
      (void)mm;
      (void)ei;
      (void)pair;
      (void)ref;
      (void)q;
      (void)d;
      (void)io;
      sz_alloc_sweep();
      sz_alloc_stats(&live_bytes, &live_count);
      for (i = 0; i < SZ_RC_KIND_COUNT; i++) {
        size_t kb = 0, kc = 0;
        sz_alloc_kind_stats((uint32_t)i, &kb, &kc);
        if (kc != 0 || kb != 0)
          _exit(2);
      }
      _exit(live_count == 0 && live_bytes == 0 ? 0 : 1);
    }
    {
      int st = 0;
      assert(waitpid(pid, &st, 0) == pid);
      assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
  }

  /* Leftover IO.pure payloads drop on last-use / free. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *s;
    SzIo *io;

    sz_alloc_stats(&base_bytes, &base_count);
    r = sz_io_unsafe_run(pure_drop(sz_string_from_cstr("ok")));
    assert(r.ok);
    assert(r.value && strcmp(sz_string_cstr((SzString *)r.value), "ok") == 0);
    sz_release(r.value);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
    assert(sz_alloc_peak_bytes() >= live_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    s = sz_string_from_cstr("drop");
    io = sz_io_pure(s);
    sz_release(s);
    sz_release(io);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Leftover delay env drops on last-use / free. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzIo *io;
    SzString *s;

    sz_alloc_stats(&base_bytes, &base_count);
    io = sz_ref_of(sz_string_from_cstr("v"));
    sz_release(io);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    s = sz_string_from_cstr("env");
    io = sz_io_delay(delay_inc, s);
    sz_release(s);
    sz_release(io);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    r = sz_io_unsafe_run(sz_ref_of(sz_string_from_cstr("run")));
    assert(r.ok);
    sz_release(r.value);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *s0 = sz_string_from_cstr("a");
      SzRef *ref = sz_ref_make(s0);
      sz_release(s0);
      s = sz_string_from_cstr("b");
      io = sz_ref_set(ref, s);
      sz_release(s);
      sz_release(io);
      sz_ref_free(ref);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      int64_t *p = (int64_t *)sz_alloc(sizeof(int64_t));
      *p = 7;
      io = sz_io_delay(delay_inc, p);
      sz_release(io);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* println + flatMap */
  SzIo *prog =
      fm_drop(sz_io_println_cstr("hello"), cont_println, NULL);
  r = sz_io_unsafe_run(prog);
  assert(r.ok);

  /* fail */
  r = sz_io_unsafe_run(fail_drop(sz_error_new(9, "boom")));
  assert(!r.ok);
  assert(r.error && strstr(sz_string_cstr(r.error->message), "boom"));
  sz_error_free(r.error);

  /* Leftover IO.fail errors drop on last-use / free. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzError *err;
    SzIo *io;

    sz_alloc_stats(&base_bytes, &base_count);
    r = sz_io_unsafe_run(fail_drop(sz_error_new(9, "boom")));
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "boom"));
    sz_error_free(r.error);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    err = sz_error_new(1, "drop");
    io = sz_io_fail(err);
    sz_release(err);
    sz_release(io);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  {
    SzError *err = sz_error_new(1, "boom");
    SzString *a = sz_error_message(err);
    SzString *b = sz_error_message(err);
    assert(a == b);
    assert(a && strstr(sz_string_cstr(a), "boom") != NULL);
    sz_release(a);
    sz_release(b);
    sz_error_free(err);
  }

  /* handleErrorWith */
  r = sz_io_unsafe_run(handle_drop(sz_io_fail_cstr("boom"),
                                               recover_boom, NULL));
  assert(r.ok);

  /* attempt */
  r = sz_io_unsafe_run(attempt_drop(sz_io_fail_cstr("nope")));
  assert(r.ok);
  {
    SzEither *e = (SzEither *)r.value;
    assert(e && !e->is_right);
    assert(e->as.left && strstr(sz_string_cstr(e->as.left->message), "nope"));
    sz_either_free(e);
  }

  {
    SzError *err = sz_error_new(1, "nope");
    SzEither *e = sz_either_left(err);
    sz_release(err);
    assert(e && !e->is_right);
    assert(e->as.left && strstr(sz_string_cstr(e->as.left->message), "nope"));
    sz_either_free(e);
  }

  r = sz_io_unsafe_run(attempt_drop(pure_drop((void *)(intptr_t)3)));
  assert(r.ok);
  {
    SzEither *e = (SzEither *)r.value;
    assert(e && e->is_right && (intptr_t)e->as.right == 3);
    sz_either_free(e);
  }

  {
    SzString *s = sz_string_from_cstr("ok");
    SzEither *e = sz_either_right(s);
    sz_release(s);
    assert(e && e->is_right);
    assert(e->as.right && strcmp(sz_string_cstr((SzString *)e->as.right), "ok") == 0);
    sz_either_free(e);
  }

  /* Leftover Either payloads drop on free. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *s;
    SzAdt *adt;

    sz_alloc_stats(&base_bytes, &base_count);
    r = sz_io_unsafe_run(attempt_drop(pure_drop(sz_string_from_cstr("ok"))));
    assert(r.ok);
    sz_either_free((SzEither *)r.value);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    r = sz_io_unsafe_run(attempt_drop(sz_io_fail_cstr("nope")));
    assert(r.ok);
    sz_either_free((SzEither *)r.value);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    s = sz_string_from_cstr("ok");
    {
      SzIo *inner = pure_drop(s);
      SzIo *att = sz_io_attempt_as_result(inner);
      sz_release(inner);
      r = sz_io_unsafe_run(att);
    }
    assert(r.ok);
    adt = (SzAdt *)r.value;
    assert(adt && sz_adt_tag(adt) == 1);
    sz_release(adt);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  {
    size_t base_bytes, base_count, live_bytes, live_count;
    sz_alloc_stats(&base_bytes, &base_count);
    void *box = sz_box_i64(73);
    SzAdt *payload = sz_adt_new(2, box);
    SzError *error = sz_error_value(payload);
    SzIo *inner = sz_io_fail(error);
    SzIo *attempt = sz_io_attempt_as_result(inner);
    sz_release(box);
    sz_release(payload);
    sz_release(error);
    sz_release(inner);
    SzIoResult result = sz_io_unsafe_run(attempt);
    assert(result.ok);
    SzAdt *out = result.value;
    assert(sz_adt_tag(out) == 0);
    SzAdt *recovered = sz_adt_payload(out);
    assert(sz_adt_tag(recovered) == 2);
    assert(sz_unbox_i64(sz_adt_payload(recovered)) == 73);
    sz_release(out);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(base_count == live_count && base_bytes == live_bytes);
  }

  /* Resource.make / use (IO acquire + IO release) */
  SzLangResource *lr;
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;

    lang_released = 0;
    sz_alloc_stats(&base_bytes, &base_count);
    lr = lang_make_tok();
    r = sz_io_unsafe_run(sz_lang_resource_use(lr, lang_use_ok, NULL));
    assert(r.ok);
    assert(lang_released == 1);
    sz_lang_resource_free(lr);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    lang_released = 0;
    sz_alloc_stats(&base_bytes, &base_count);
    lr = lang_make_tok();
    r = sz_io_unsafe_run(sz_lang_resource_use(lr, lang_use_fail, NULL));
    assert(!r.ok);
    assert(lang_released == 1);
    sz_error_free(r.error);
    sz_lang_resource_free(lr);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Release IO success payload drops in lang_fin_free_ok. */
  {
    SzIo *acq;
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;

    sz_alloc_stats(&base_bytes, &base_count);
    acq = pure_drop(sz_string_from_cstr("tok"));
    lr = sz_lang_resource_make(acq, lang_release_pure_str, NULL);
    sz_release(acq);
    r = sz_io_unsafe_run(sz_lang_resource_use(lr, lang_use_ok, NULL));
    assert(r.ok);
    sz_lang_resource_free(lr);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Resource.use keeps a captured list env after the caller drops it. */
  {
    SzString *msg;
    SzList *env;
    SzIo *acq;
    SzIo *use_io;
    size_t base_count = 0, base_bytes = 0;
    size_t live_count = 0, live_bytes = 0;

    acq = pure_drop(sz_string_from_cstr("tok"));
    sz_alloc_stats(&base_bytes, &base_count);
    msg = sz_string_from_cstr("cap");
    env = sz_list_cons(msg, sz_list_nil());
    sz_release(msg);
    lr = sz_lang_resource_make(acq, lang_release, env);
    sz_release(env);
    sz_lang_resource_free(lr);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    sz_release(acq);

    lang_released = 0;
    msg = sz_string_from_cstr("cap");
    env = sz_list_cons(msg, sz_list_nil());
    sz_release(msg);
    lr = lang_make_tok();
    use_io = sz_lang_resource_use(lr, lang_use_println_env, env);
    sz_release(env);
    r = sz_io_unsafe_run(use_io);
    assert(r.ok);
    assert(lang_released == 1);
    sz_lang_resource_free(lr);
  }

  /* IO.ensure runs finalizer on success */
  ensured_flag = 0;
  r = sz_io_unsafe_run(
      ensure_drop(pure_drop((void *)(intptr_t)1),
                  sz_io_delay(ensure_mark_thunk, NULL)));
  assert(r.ok);
  assert((intptr_t)r.value == 1);
  assert(ensured_flag == 1);

  /* IO.ensure runs finalizer on failure */
  ensured_flag = 0;
  r = sz_io_unsafe_run(
      ensure_drop(sz_io_fail_cstr("boom"), sz_io_delay(ensure_mark_thunk, NULL)));
  assert(!r.ok);
  assert(ensured_flag == 1);
  sz_error_free(r.error);

  /* Inner success payload drops when the finalizer fails. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;

    sz_alloc_stats(&base_bytes, &base_count);
    r = sz_io_unsafe_run(
        ensure_drop(pure_drop(sz_string_from_cstr("x")), sz_io_fail_cstr("boom")));
    assert(!r.ok);
    sz_error_free(r.error);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Nested ensure: cancel drops the inner finalizer success value. */
  {
    SzIo *park;
    SzIo *inner_fin;
    SzIo *inner;
    SzIo *outer_fin;
    SzIo *nested;
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;

    sz_testrt_install();
    sz_alloc_stats(&base_bytes, &base_count);
    park = sz_io_sleep_ms(100);
    inner_fin = pure_drop(sz_string_from_cstr("inner-fin"));
    inner = sz_io_ensure(park, inner_fin);
    sz_release(park);
    sz_release(inner_fin);
    outer_fin = pure_drop(NULL);
    nested = sz_io_ensure(inner, outer_fin);
    sz_release(inner);
    sz_release(outer_fin);
    r = sz_io_unsafe_run(fm_drop(fork_drop(nested), fiber_interrupt_direct, NULL));
    assert(r.ok);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
    sz_testrt_reset();
  }

  /* Resource releases when cancelled as race loser (TestRuntime: both park, then short wins). */
  {
    sz_testrt_install();
    lang_released = 0;
    lr = lang_make_tok();
    r = sz_io_unsafe_run(
        race_drop(sz_lang_resource_use(lr, lang_use_sleep, NULL),
                   sz_io_sleep_ms(1)));
    assert(r.ok);
    assert(lang_released == 1);
    sz_lang_resource_free(lr);
    sz_testrt_reset();
  }

  /* IO.timeout: inner wins and keeps its value. */
  {
    sz_testrt_install();
    r = sz_io_unsafe_run(timeout_drop(50, pure_drop((void *)(intptr_t)7)));
    assert(r.ok);
    assert((intptr_t)r.value == 7);
    sz_testrt_reset();
  }

  /* IO.timeout: inner failure is not rewritten as timeout. */
  {
    sz_testrt_install();
    r = sz_io_unsafe_run(timeout_drop(50, sz_io_fail_cstr("boom")));
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "boom") != NULL);
    sz_error_free(r.error);
    sz_testrt_reset();
  }

  /* IO.timeout: sleep-fail wins; Resource release still runs. */
  {
    sz_testrt_install();
    lang_released = 0;
    lr = lang_make_tok();
    r = sz_io_unsafe_run(
        timeout_drop(1, sz_lang_resource_use(lr, lang_use_sleep, NULL)));
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "timeout") != NULL);
    assert(lang_released == 1);
    sz_error_free(r.error);
    sz_lang_resource_free(lr);
    sz_testrt_reset();
  }

  /* IO.repeatN: n extra runs after the first; last value wins. */
  delay_calls = 0;
  r = sz_io_unsafe_run(repeat_n_drop(2, sz_io_delay(delay_inc, NULL)));
  assert(r.ok);
  assert((intptr_t)r.value == 42);
  assert(delay_calls == 3);

  delay_calls = 0;
  r = sz_io_unsafe_run(repeat_n_drop(0, sz_io_delay(delay_inc, NULL)));
  assert(r.ok);
  assert(delay_calls == 1);

  delay_calls = 0;
  r = sz_io_unsafe_run(repeat_n_drop(-3, sz_io_delay(delay_inc, NULL)));
  assert(r.ok);
  assert(delay_calls == 1);

  delay_calls = 0;
  r = sz_io_unsafe_run(repeat_n_drop(5, sz_io_fail_cstr("boom")));
  assert(!r.ok);
  assert(delay_calls == 0);
  assert(r.error && strstr(sz_string_cstr(r.error->message), "boom") != NULL);
  sz_error_free(r.error);

  /* Repeat discards extra IO.pure retains; last value is the run result. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;

    sz_alloc_stats(&base_bytes, &base_count);
    r = sz_io_unsafe_run(repeat_n_drop(2, pure_drop(sz_string_from_cstr("rep"))));
    assert(r.ok);
    assert(r.value && strcmp(sz_string_cstr((SzString *)r.value), "rep") == 0);
    sz_release(r.value);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Shared kit delay (repeatN/retryN) borrows env. Loops must not free it. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *s;
    SzRef *ref;
    SzQueue *q;
    SzDeferred *def;
    int i;

    sz_alloc_stats(&base_bytes, &base_count);
    s = sz_string_from_cstr("v");
    ref = sz_ref_make(s);
    sz_release(s);
    r = sz_io_unsafe_run(repeat_n_drop(0, sz_ref_get(ref)));
    assert(r.ok);
    assert(r.value && strcmp(sz_string_cstr((SzString *)r.value), "v") == 0);
    sz_release(r.value);
    r = sz_io_unsafe_run(repeat_n_drop(2, sz_ref_get(ref)));
    assert(r.ok);
    sz_release(r.value);
    r = sz_io_unsafe_run(retry_n_drop(2, sz_ref_get(ref)));
    assert(r.ok);
    sz_release(r.value);
    r = sz_io_unsafe_run(repeat_n_drop(2, sz_ref_set(ref, ref->value)));
    assert(r.ok);
    assert(ref->value && strcmp(sz_string_cstr((SzString *)ref->value), "v") == 0);
    r = sz_io_unsafe_run(repeat_n_drop(0, sz_ref_of_cstr("of")));
    assert(r.ok);
    sz_release(r.value);
    sz_ref_free(ref);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    q = sz_queue_make();
    s = sz_string_from_cstr("x");
    r = sz_io_unsafe_run(repeat_n_drop(2, sz_queue_offer(q, s)));
    sz_release(s);
    assert(r.ok);
    assert(sz_queue_size(q) == 3);
    for (i = 0; i < 3; i++) {
      r = sz_io_unsafe_run(sz_queue_take(q));
      assert(r.ok);
      sz_release(r.value);
    }
    sz_queue_free(q);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    /* A loop re-steps the same take node. The handle slot must survive.
     * repeatN(2) runs the inner three times. */
    sz_alloc_stats(&base_bytes, &base_count);
    q = sz_queue_make();
    s = sz_string_from_cstr("t");
    sz_retain(s);
    sz_retain(s);
    sz_retain(s);
    sz_queue_enqueue(q, s);
    sz_queue_enqueue(q, s);
    sz_queue_enqueue(q, s);
    r = sz_io_unsafe_run(repeat_n_drop(2, sz_io_queue_take(q)));
    assert(r.ok);
    assert(r.value && strcmp(sz_string_cstr((SzString *)r.value), "t") == 0);
    sz_release(r.value);
    assert(sz_queue_size(q) == 0);
    sz_release(s);
    sz_queue_free(q);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    def = sz_deferred_make();
    s = sz_string_from_cstr("y");
    r = sz_io_unsafe_run(repeat_n_drop(2, sz_deferred_complete(def, s)));
    sz_release(s);
    assert(r.ok);
    r = sz_io_unsafe_run(sz_deferred_get(def));
    assert(r.ok);
    assert(r.value && strcmp(sz_string_cstr((SzString *)r.value), "y") == 0);
    sz_release(r.value);
    /* Same share rule for Deferred.get: repeatN must not drain the slot. */
    r = sz_io_unsafe_run(repeat_n_drop(2, sz_deferred_get(def)));
    assert(r.ok);
    assert(r.value && strcmp(sz_string_cstr((SzString *)r.value), "y") == 0);
    sz_release(r.value);
    sz_deferred_free(def);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* IO.retryN: extra retries on failure; last success / last error. */
  retry_hits = 0;
  r = sz_io_unsafe_run(retry_n_drop(
      5, fm_drop(sz_io_delay(retry_count, NULL), retry_until_3, NULL)));
  assert(r.ok);
  assert((intptr_t)r.value == 3);
  assert(retry_hits == 3);

  retry_hits = 0;
  r = sz_io_unsafe_run(retry_n_drop(
      1, fm_drop(sz_io_delay(retry_count, NULL), always_fail_cont, NULL)));
  assert(!r.ok);
  assert(retry_hits == 2);
  assert(r.error && strstr(sz_string_cstr(r.error->message), "always") != NULL);
  sz_error_free(r.error);

  retry_hits = 0;
  r = sz_io_unsafe_run(retry_n_drop(
      0, fm_drop(sz_io_delay(retry_count, NULL), always_fail_cont, NULL)));
  assert(!r.ok);
  assert(retry_hits == 1);
  sz_error_free(r.error);

  retry_hits = 0;
  r = sz_io_unsafe_run(retry_n_drop(2, pure_drop((void *)(intptr_t)9)));
  assert(r.ok);
  assert((intptr_t)r.value == 9);
  assert(retry_hits == 0);

  /* Deadlock cancels the parked root and drains its IO.ensure finalizers. */
  {
    SzQueue *q = sz_queue_make();
    SzIo *take = sz_io_queue_take(q);
    SzIo *fin = sz_io_delay(delay_inc, NULL);
    SzIo *io = sz_io_ensure(take, fin);
    sz_release(take);
    sz_release(fin);
    delay_calls = 0;
    r = sz_io_unsafe_run(io);
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "deadlock") != NULL);
    sz_error_free(r.error);
    assert(delay_calls == 1);
    sz_queue_free(q);
  }

  /* Retry drops extra IO.fail retains; last error is the run result. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;

    sz_alloc_stats(&base_bytes, &base_count);
    r = sz_io_unsafe_run(retry_n_drop(2, sz_io_fail_cstr("boom")));
    assert(!r.ok);
    sz_error_free(r.error);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* IO.forever: race loser when a sibling sleeper wins (TestRuntime). */
  {
    SzIo *inner;
    SzIo *loop;
    sz_testrt_install();
    inner = sz_io_sleep_ms(1);
    loop = sz_io_forever(inner);
    sz_release(inner);
    r = sz_io_unsafe_run(race_drop(loop, sz_io_sleep_ms(5)));
    assert(r.ok);
    sz_testrt_reset();
  }

  /* IO.forever cancelled through Fiber.interrupt. Resource release still runs. */
  {
    SzIo *body;
    SzIo *loop;
    sz_testrt_install();
    lang_released = 0;
    lr = lang_make_tok();
    body = sz_lang_resource_use(lr, lang_use_sleep, NULL);
    loop = sz_io_forever(body);
    sz_release(body);
    r = sz_io_unsafe_run(fm_drop(
        fork_drop(loop), fiber_interrupt_then_join, NULL));
    assert(r.ok);
    assert(lang_released == 1);
    sz_lang_resource_free(lr);
    sz_testrt_reset();
  }

  /* IO.foreach collects mapper results. Empty is nil. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_nil()));
    SzList *out;
    SzIo *io = sz_io_foreach(xs, stream_bang, NULL);
    r = sz_io_unsafe_run(io);
    assert(r.ok);
    out = (SzList *)r.value;
    assert(sz_list_len(out) == 2);
    assert(strcmp(sz_string_cstr((SzString *)out->head), "a!") == 0);
    assert(out->tail &&
           strcmp(sz_string_cstr((SzString *)out->tail->head), "b!") == 0);
    sz_list_free(out);
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
  }

  {
    SzIo *io = sz_io_foreach(NULL, stream_bang, NULL);
    r = sz_io_unsafe_run(io);
    assert(r.ok);
    assert(r.value == NULL);
  }

  /* IO.foreachDiscard walks every cell and yields Unit. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_nil()));
    foreach_hits = 0;
    r = sz_io_unsafe_run(sz_io_foreach_discard(xs, foreach_unit, NULL));
    assert(r.ok);
    assert(r.value == NULL);
    assert(foreach_hits == 2);
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
  }

  /* Failure stops later cells and frees the pack. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_nil()));
    foreach_hits = 0;
    sz_alloc_stats(&base_bytes, &base_count);
    r = sz_io_unsafe_run(sz_io_foreach(xs, foreach_fail_second, NULL));
    assert(!r.ok);
    sz_error_free(r.error);
    assert(foreach_hits == 2);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
  }

  /* IO.when / unless pick inner or Unit. Unused inner drops. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *s = sz_string_from_cstr("when-ok");
    SzIo *inner = sz_io_println(s);
    SzIo *io;
    sz_release(s);
    io = sz_io_when(1, inner);
    sz_release(inner);
    r = sz_io_unsafe_run(io);
    assert(r.ok);

    sz_alloc_stats(&base_bytes, &base_count);
    inner = sz_io_fail_cstr("when-skip");
    io = sz_io_when(0, inner);
    sz_release(inner);
    r = sz_io_unsafe_run(io);
    assert(r.ok);
    assert(r.value == NULL);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    inner = sz_io_println_cstr("unless-ok");
    io = sz_io_unless(0, inner);
    sz_release(inner);
    r = sz_io_unsafe_run(io);
    assert(r.ok);

    inner = sz_io_fail_cstr("unless-skip");
    io = sz_io_unless(1, inner);
    sz_release(inner);
    r = sz_io_unsafe_run(io);
    assert(r.ok);
  }

  /* Fiber.fork/join: child value is the join result. */
  {
    SzIo *child = pure_drop((void *)(intptr_t)42);
    r = sz_io_unsafe_run(
        fm_drop(fork_drop(child), fiber_join_cont, NULL));
    assert(r.ok);
    assert((intptr_t)r.value == 42);
  }

  /* Join retains a distinct RC. Fiber free drops the slot. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;

    sz_alloc_stats(&base_bytes, &base_count);
    r = sz_io_unsafe_run(fm_drop(
        fork_drop(pure_drop(sz_string_from_cstr("join"))), fiber_join_cont,
        NULL));
    assert(r.ok);
    assert(r.value && strcmp(sz_string_cstr((SzString *)r.value), "join") == 0);
    sz_release(r.value);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    r = sz_io_unsafe_run(fm_drop(
        fork_drop(pure_drop(sz_string_from_cstr("orphan"))), after_fork_ignore,
        NULL));
    assert(r.ok);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Fiber.interrupt cancels a sleeper; join fails; Resource release runs. */
  {
    sz_testrt_install();
    lang_released = 0;
    lr = lang_make_tok();
    r = sz_io_unsafe_run(fm_drop(
        fork_drop(sz_lang_resource_use(lr, lang_use_sleep, NULL)),
        fiber_interrupt_then_join, NULL));
    assert(r.ok);
    assert(lang_released == 1);
    sz_lang_resource_free(lr);
    sz_testrt_reset();
  }

  /* Cancel Resource.use right after fork. Acquire, the ensure frame, and the
   * first use effect run in one scheduler step, so the use body runs once
   * and release still runs. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;

    lang_released = 0;
    lang_use_stepped = 0;
    sz_alloc_stats(&base_bytes, &base_count);
    lr = lang_make_tok();
    r = sz_io_unsafe_run(fm_drop(
        fork_drop(sz_lang_resource_use(lr, lang_use_step, NULL)),
        fiber_interrupt_direct, NULL));
    assert(r.ok);
    assert(lang_use_stepped == 1);
    assert(lang_released == 1);
    sz_lang_resource_free(lr);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Cancel Resource.use during a parking acquire. Release must not run. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzIo *acq;

    sz_testrt_install();
    lang_released = 0;
    lang_used = 0;
    sz_alloc_stats(&base_bytes, &base_count);
    acq = sz_io_sleep_ms(100);
    lr = sz_lang_resource_make(acq, lang_release, NULL);
    sz_release(acq);
    r = sz_io_unsafe_run(fm_drop(
        fork_drop(sz_lang_resource_use(lr, lang_use_mark, NULL)),
        fiber_interrupt_direct, NULL));
    assert(r.ok);
    assert(lang_used == 0);
    assert(lang_released == 0);
    sz_lang_resource_free(lr);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
    sz_testrt_reset();
  }

  /* Unjoined fork is cancelled when the root completes (no long sleep). */
  {
    int64_t t0 = sz_clock_monotonic_ms_sync();
    int64_t t1;
    r = sz_io_unsafe_run(
        fm_drop(fork_drop(sz_io_sleep_ms(300)), after_fork_ignore, NULL));
    t1 = sz_clock_monotonic_ms_sync();
    assert(r.ok);
    assert(t1 - t0 < 80);
  }

  /* Ref */
  r = sz_io_unsafe_run(fm_drop(sz_ref_of_cstr("a"), after_ref, NULL));
  assert(r.ok);

  {
    SzString *s = sz_string_from_cstr("a");
    SzRef *ref = sz_ref_make(s);
    sz_release(s);
    assert(ref && strcmp(sz_string_cstr((SzString *)ref->value), "a") == 0);
    {
      SzString *n = sz_string_from_cstr("b");
      r = sz_io_unsafe_run(sz_ref_set(ref, n));
      sz_release(n);
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)ref->value), "b") == 0);
    }
    r = sz_io_unsafe_run(sz_ref_get(ref));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "b") == 0);
    sz_release(r.value);
    assert(strcmp(sz_string_cstr((SzString *)ref->value), "b") == 0);
    sz_ref_free(ref);
  }

  /* Ref[Int] + update */
  {
    void *b0 = sz_box_i64(1);
    SzRef *ref = sz_ref_make(b0);
    sz_release(b0);
    {
      void *b2 = sz_box_i64(2);
      r = sz_io_unsafe_run(sz_ref_set(ref, b2));
      sz_release(b2);
      assert(r.ok);
    }
    r = sz_io_unsafe_run(sz_ref_get(ref));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 2);
    sz_release(r.value);
    r = sz_io_unsafe_run(sz_ref_update(ref, inc_i64, NULL));
    assert(r.ok);
    assert(sz_unbox_i64(ref->value) == 3);
    r = sz_io_unsafe_run(sz_ref_update_and_get(ref, inc_i64, NULL));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 4);
    sz_release(r.value);
    assert(sz_unbox_i64(ref->value) == 4);
    sz_ref_free(ref);
  }

  /* Deferred */
  {
    SzDeferred *def = sz_deferred_make();
    r = sz_io_unsafe_run(sz_deferred_complete_cstr(def, "ok"));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_deferred_get(def));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "ok") == 0);
    sz_release(r.value);
    assert(strcmp(sz_string_cstr((SzString *)def->value), "ok") == 0);

    {
      SzDeferred *d2 = sz_deferred_make();
      SzString *s = sz_string_from_cstr("y");
      r = sz_io_unsafe_run(sz_deferred_complete(d2, s));
      sz_release(s);
      assert(r.ok);
      r = sz_io_unsafe_run(sz_deferred_get(d2));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "y") == 0);
      sz_release(r.value);
      assert(strcmp(sz_string_cstr((SzString *)d2->value), "y") == 0);
      {
        SzString *late = sz_string_from_cstr("z");
        r = sz_io_unsafe_run(sz_deferred_complete(d2, late));
        sz_release(late);
        assert(r.ok);
      }
      r = sz_io_unsafe_run(sz_deferred_get(d2));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "y") == 0);
      sz_release(r.value);
      assert(strcmp(sz_string_cstr((SzString *)d2->value), "y") == 0);
      sz_deferred_free(d2);
    }
    {
      SzDeferred *d3 = sz_deferred_make();
      SzError *err = sz_error_new(1, "nope");
      r = sz_io_unsafe_run(sz_deferred_fail(d3, err));
      sz_release(err);
      assert(r.ok);
      r = sz_io_unsafe_run(sz_deferred_get(d3));
      assert(!r.ok);
      assert(r.error &&
             strstr(sz_string_cstr(r.error->message), "nope") != NULL);
      sz_error_free(r.error);
      sz_deferred_free(d3);
    }
    {
      size_t kb0 = 0, kc0 = 0, kb1 = 0, kc1 = 0;
      SzDeferred *dc;
      sz_alloc_kind_stats(SZ_RC_DEFERRED, &kb0, &kc0);
      dc = sz_deferred_make();
      r = sz_io_unsafe_run(fm_drop(
          fork_drop(sz_deferred_get(dc)), fiber_interrupt_then_join, NULL));
      assert(r.ok);
      sz_deferred_free(dc);
      sz_alloc_kind_stats(SZ_RC_DEFERRED, &kb1, &kc1);
      assert(kc1 == kc0);
      (void)kb0;
      (void)kb1;
    }
    sz_deferred_free(def);
  }

  /* Queue */
  {
    SzQueue *q = sz_queue_make();
    r = sz_io_unsafe_run(sz_queue_offer_cstr(q, "x"));
    assert(r.ok);
    assert(sz_queue_size(q) == 1);
    r = sz_io_unsafe_run(sz_queue_take(q));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "x") == 0);
    sz_release(r.value);

    {
      SzString *s = sz_string_from_cstr("y");
      r = sz_io_unsafe_run(sz_queue_offer(q, s));
      sz_release(s);
      assert(r.ok);
      r = sz_io_unsafe_run(sz_queue_take(q));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "y") == 0);
      sz_release(r.value);
    }
    sz_queue_free(q);
  }

  /* Queue[Int] / Deferred[Int] */
  {
    SzQueue *q = sz_queue_make();
    void *n = sz_box_i64(7);
    r = sz_io_unsafe_run(sz_queue_offer(q, n));
    sz_release(n);
    assert(r.ok);
    r = sz_io_unsafe_run(sz_queue_take(q));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 7);
    sz_release(r.value);
    sz_queue_free(q);
  }
  {
    SzDeferred *d = sz_deferred_make();
    void *n = sz_box_i64(8);
    r = sz_io_unsafe_run(sz_deferred_complete(d, n));
    sz_release(n);
    assert(r.ok);
    r = sz_io_unsafe_run(sz_deferred_get(d));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 8);
    sz_release(r.value);
    sz_deferred_free(d);
  }

  /* Queue ring: take from the front, then offer until the ring wraps and grows. */
  {
    static const char *items[] = {"0", "1", "2", "3", "4", "5", "6", "7",
                                  "8", "9", "10", "11"};
    SzQueue *q = sz_queue_make();
    size_t i;
    for (i = 0; i < 8; i++) {
      r = sz_io_unsafe_run(sz_queue_offer_cstr(q, items[i]));
      assert(r.ok);
    }
    assert(sz_queue_size(q) == 8);
    for (i = 0; i < 3; i++) {
      r = sz_io_unsafe_run(sz_queue_take(q));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), items[i]) == 0);
      sz_release(r.value);
    }
    assert(sz_queue_size(q) == 5);
    for (i = 8; i < 12; i++) {
      r = sz_io_unsafe_run(sz_queue_offer_cstr(q, items[i]));
      assert(r.ok);
    }
    assert(sz_queue_size(q) == 9);
    for (i = 3; i < 12; i++) {
      r = sz_io_unsafe_run(sz_queue_take(q));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), items[i]) == 0);
      sz_release(r.value);
    }
    assert(sz_queue_size(q) == 0);
    sz_queue_free(q);
  }

  /* Leftover Queue / Ref / Deferred payloads drop on free. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzQueue *q;
    SzRef *ref;
    SzDeferred *def;
    SzString *s;

    sz_alloc_stats(&base_bytes, &base_count);
    q = sz_queue_make();
    r = sz_io_unsafe_run(sz_queue_offer_cstr(q, "leftover"));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_queue_offer_cstr(q, "also"));
    assert(r.ok);
    assert(sz_queue_size(q) == 2);
    sz_queue_free(q);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    q = sz_queue_make();
    s = sz_string_from_cstr("offer");
    {
      SzIo *io = sz_queue_offer(q, s);
      sz_release(s);
      sz_release(io);
    }
    sz_queue_free(q);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    s = sz_string_from_cstr("keep");
    ref = sz_ref_make(s);
    sz_release(s);
    {
      SzString *n = sz_string_from_cstr("next");
      r = sz_io_unsafe_run(sz_ref_set(ref, n));
      sz_release(n);
      assert(r.ok);
    }
    sz_ref_free(ref);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    /* Ref.set of the same pointer must not leak. */
    sz_alloc_stats(&base_bytes, &base_count);
    s = sz_string_from_cstr("same");
    ref = sz_ref_make(s);
    sz_release(s);
    r = sz_io_unsafe_run(sz_ref_set(ref, ref->value));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_ref_get(ref));
    assert(r.ok);
    {
      void *v = r.value;
      r = sz_io_unsafe_run(sz_ref_set(ref, v));
      assert(r.ok);
      sz_release(v);
    }
    sz_ref_free(ref);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    def = sz_deferred_make();
    sz_deferred_free(def);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    def = sz_deferred_make();
    r = sz_io_unsafe_run(sz_deferred_complete_cstr(def, "done"));
    assert(r.ok);
    sz_deferred_free(def);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    def = sz_deferred_make();
    s = sz_string_from_cstr("unused");
    {
      SzIo *io = sz_deferred_complete(def, s);
      sz_release(s);
      sz_release(io);
    }
    sz_deferred_free(def);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *path = sz_string_from_cstr("x.txt");
      SzString *body = sz_string_from_cstr("hi");
      SzIo *io = sz_fs_write(path, body);
      sz_release(path);
      sz_release(body);
      sz_release(io);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *url = sz_string_from_cstr("http://example.test/ping");
      SzIo *io = sz_net_http_get(url, NULL);
      sz_release(url);
      sz_release(io);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *url = sz_string_from_cstr("http://192.0.2.1:9/x");
      r = sz_io_unsafe_run(
          race_drop(sz_net_http_get(url, NULL), sz_io_sleep_ms(20)));
      sz_release(url);
      assert(r.ok);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *henv = sz_string_from_cstr("henv");
      r = sz_io_unsafe_run(
          race_drop(sz_net_serve(18601, serve_path_ok, henv),
                    sz_io_sleep_ms(20)));
      sz_release(henv);
      assert(r.ok);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *cmd = sz_string_from_cstr("true");
      SzIo *io = sz_sys_exec(cmd);
      sz_release(cmd);
      sz_release(io);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *henv = sz_string_from_cstr("henv");
      SzIo *once = sz_net_serve_once(8080, serve_path_ok, henv);
      SzIo *loop = sz_net_serve(8080, serve_path_ok, henv);
      sz_release(henv);
      sz_release(once);
      sz_release(loop);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzLangResource *lr = lang_make_tok();
      SzString *uen = sz_string_from_cstr("use-env");
      SzIo *io = sz_lang_resource_use(lr, lang_use_ok, uen);
      sz_release(uen);
      sz_lang_resource_free(lr);
      sz_release(io);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *key = sz_string_from_cstr("SCUZZ_LEFTOVER_GETENV");
      SzIo *io = sz_sys_getenv(key);
      sz_release(key);
      sz_release(io);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzIo *alive = sz_sys_alive(4242);
      SzIo *killed = sz_sys_kill(4242);
      sz_release(alive);
      sz_release(killed);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *cmd = sz_string_from_cstr("true");
      SzIo *io = sz_sys_spawn(cmd);
      sz_release(cmd);
      sz_release(io);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *s = sz_string_from_cstr("leftover-write");
      SzIo *io = sz_sys_write(s);
      sz_release(s);
      sz_release(io);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzIo *io = sz_sys_read(3);
      sz_release(io);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzIo *io = sz_testrt_sys_read(3);
      sz_release(io);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzIo *io = sz_random_next_int(10);
      sz_release(io);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *path = sz_string_from_cstr("leftover-fs.txt");
      SzIo *rd = sz_fs_read(path);
      SzIo *ls = sz_fs_list(path);
      SzIo *mk = sz_fs_mkdirs(path);
      SzIo *cn = sz_fs_canonicalize(path);
      SzIo *ex = sz_fs_exists(path);
      SzIo *del = sz_fs_delete(path);
      SzIo *ren = sz_fs_rename(path, path);
      SzIo *wk = sz_fs_walk(path);
      sz_release(path);
      sz_release(rd);
      sz_release(ls);
      sz_release(mk);
      sz_release(cn);
      sz_release(ex);
      sz_release(del);
      sz_release(ren);
      sz_release(wk);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Json.parse / stringify - Result[Json] / Result[String]; compact ASCII. */
  {
    json_expect_roundtrip(
        "[{\"severity\":\"error\",\"message\":\"x\",\"line\":2,\"column\":3}]");
    json_expect_roundtrip("null");
    json_expect_roundtrip("{\"ok\":true,\"n\":1,\"s\":\"a\"}");
    json_expect_err("9223372036854775808");
    {
      SzAdt *r = json_expect_ok("\"\\uD834\\uDD1E\"");
      SzAdt *js = (SzAdt *)sz_adt_payload(r);
      SzString *payload = (SzString *)sz_adt_payload(js);
      const unsigned char *bytes = (const unsigned char *)sz_string_cstr(payload);
      assert(sz_adt_tag(js) == 4);
      assert(sz_string_len(payload) == 4);
      assert(bytes[0] == 0xF0 && bytes[1] == 0x9D && bytes[2] == 0x84 &&
             bytes[3] == 0x9E);
      sz_release(r);
    }
    json_expect_err("\"\\uD834\"");
    json_expect_err("\"\\uDD1E\"");
    json_expect_stringify_err(json_float_of(INFINITY));
    json_expect_stringify_err(json_float_of(NAN));
    json_expect_err("1e999");
    {
      SzAdt *deep = sz_adt_new(0, NULL);
      int i;
      for (i = 0; i < 257; i++) {
        SzList *nil = sz_list_nil();
        SzList *xs = sz_list_cons(deep, nil);
        sz_release(deep);
        sz_release(nil);
        deep = sz_adt_new(5, xs);
        sz_release(xs);
      }
      json_expect_stringify_err(deep);
    }
    json_expect_err("{");
    json_expect_err("not-json");
  }

  /* Json malformed tokens, float fraction, escapes, and the depth boundary. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    sz_alloc_stats(&base_bytes, &base_count);
    json_expect_err("[1,]");
    json_expect_err("{\"a\":1,}");
    json_expect_err("[,]");
    json_expect_err("01");
    json_expect_err("-");
    json_expect_err("1.");
    json_expect_err(".5");
    json_expect_err("1e");
    json_expect_err("1e+");
    json_expect_err("truex");
    json_expect_err("nul");
    json_expect_err("[nulll]");
    json_expect_err("[true false]");
    /* Integral floats keep a fraction so they re-parse as Float. */
    json_expect_roundtrip("[1.0,100.0,-0.0,1500.0]");
    /* Escaped control chars round trip as \u00XX. */
    json_expect_roundtrip("\"\\u0000\\u001f\"");
    /* The \b short escape normalizes to \u0008 on write. */
    {
      SzAdt *pr = json_expect_ok("\"a\\bb\"");
      SzAdt *sr = sz_json_stringify((SzAdt *)sz_adt_payload(pr));
      assert(sz_adt_tag(sr) == 1);
      assert(strcmp(sz_string_cstr((SzString *)sz_adt_payload(sr)),
                    "\"a\\u0008b\"") == 0);
      sz_release(sr);
      sz_release(pr);
    }
    /* Depth boundary: 255 nested Arr cells parse and stringify; 256 fail. */
    {
      SzAdt *deep = sz_adt_new(0, NULL);
      int i;
      for (i = 0; i < 255; i++) {
        SzList *xs = sz_list_cons(deep, sz_list_nil());
        sz_release(deep);
        deep = sz_adt_new(5, xs);
        sz_release(xs);
      }
      {
        SzAdt *sr = sz_json_stringify(deep);
        SzAdt *pr;
        assert(sz_adt_tag(sr) == 1);
        pr = sz_json_parse((SzString *)sz_adt_payload(sr));
        assert(sz_adt_tag(pr) == 1);
        sz_release(pr);
        sz_release(sr);
        sz_release(deep);
      }
    }
    {
      SzAdt *deep = sz_adt_new(0, NULL);
      int i;
      for (i = 0; i < 256; i++) {
        SzList *xs = sz_list_cons(deep, sz_list_nil());
        sz_release(deep);
        deep = sz_adt_new(5, xs);
        sz_release(xs);
      }
      json_expect_stringify_err(deep);
    }
    {
      char text[2 * 256 + 8];
      size_t pos = 0;
      int i;
      for (i = 0; i < 256; i++)
        text[pos++] = '[';
      memcpy(text + pos, "null", 4);
      pos += 4;
      for (i = 0; i < 256; i++)
        text[pos++] = ']';
      text[pos] = '\0';
      json_expect_err(text);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Json kit edges: duplicate keys, non-Obj/Arr arguments, set order. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzAdt *dr = json_expect_ok("{\"a\":1,\"a\":2}");
      SzAdt *j = (SzAdt *)sz_adt_payload(dr);
      SzAdt *or2 = json_expect_ok("{\"a\":1,\"b\":2}");
      SzAdt *j2 = (SzAdt *)sz_adt_payload(or2);
      SzAdt *ir = json_expect_ok("7");
      SzAdt *i7 = (SzAdt *)sz_adt_payload(ir);
      SzAdt *ar = json_expect_ok("[1,2]");
      SzAdt *arr = (SzAdt *)sz_adt_payload(ar);
      SzAdt *nr = json_expect_ok("9");
      SzAdt *nv = (SzAdt *)sz_adt_payload(nr);
      SzString *ka = sz_string_from_cstr("a");
      SzString *kb = sz_string_from_cstr("b");
      SzString *kc = sz_string_from_cstr("c");
      SzAdt *m1;
      SzAdt *m2;
      SzAdt *m3;
      SzAdt *rm;
      SzAdt *set_b;
      SzAdt *set_c;
      SzList *kk;
      SzList *pp;
      SzList *neg;
      SzList *keys_b;
      SzList *keys_c;
      /* A duplicate key reads the first entry. */
      assert(sz_json_get_int(j, ka, 0) == 1);
      /* merge: a non-Obj side keeps the other side, or `b` when neither. */
      m1 = sz_json_merge(i7, j);
      m2 = sz_json_merge(j, i7);
      m3 = sz_json_merge(i7, i7);
      assert(m1 == j);
      assert(m2 == j);
      assert(sz_json_int_or(m3, 0) == 7);
      /* remove on a non-Obj retains `j`. keys / pairs on a non-Obj are
       * empty. at with a negative index is empty. */
      rm = sz_json_remove(i7, ka);
      assert(rm == i7);
      kk = sz_json_keys(i7);
      assert(sz_list_is_empty(kk));
      pp = sz_json_pairs(i7);
      assert(sz_list_is_empty(pp));
      neg = sz_json_at(arr, -1);
      assert(sz_list_is_empty(neg));
      /* set keeps order: a replace stays in place, a new key goes last. */
      set_b = sz_json_set(j2, kb, nv);
      set_c = sz_json_set(j2, kc, nv);
      keys_b = sz_json_keys(set_b);
      keys_c = sz_json_keys(set_c);
      assert(sz_list_len(keys_b) == 2);
      assert(sz_string_eq((SzString *)sz_list_head(keys_b), ka) == 1);
      assert(sz_string_eq((SzString *)sz_list_head(sz_list_tail(keys_b)), kb) == 1);
      assert(sz_list_len(keys_c) == 3);
      assert(sz_string_eq(
                 (SzString *)sz_list_head(sz_list_tail(sz_list_tail(keys_c))),
                 kc) == 1);
      sz_release(keys_b);
      sz_release(keys_c);
      sz_release(set_b);
      sz_release(set_c);
      sz_release(neg);
      sz_release(pp);
      sz_release(kk);
      sz_release(rm);
      sz_release(m1);
      sz_release(m2);
      sz_release(m3);
      sz_release(ka);
      sz_release(kb);
      sz_release(kc);
      sz_release(dr);
      sz_release(or2);
      sz_release(ir);
      sz_release(ar);
      sz_release(nr);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Json query kit: get / keys / arr / at / has / as* / *Or / merge. */
  {
    SzAdt *pr = json_expect_ok("{\"a\":1,\"b\":[true,null],\"s\":\"hi\"}");
    SzAdt *j = (SzAdt *)sz_adt_payload(pr);
    SzString *ka = sz_string_from_cstr("a");
    SzString *kb = sz_string_from_cstr("b");
    SzString *ks = sz_string_from_cstr("s");
    SzString *km = sz_string_from_cstr("missing");
    SzString *dflt = sz_string_from_cstr("z");
    SzString *got_s;
    SzList *got;
    SzList *keys;
    SzList *bgot;
    SzList *arr;
    SzList *at1;
    SzList *miss;
    SzAdt *merged;
    assert(sz_json_is_obj(j) == 1);
    assert(sz_json_is_null(j) == 0);
    assert(sz_json_has(j, ka) == 1);
    assert(sz_json_has(j, km) == 0);
    assert(sz_json_get_int(j, ka, -1) == 1);
    assert(sz_json_get_int(j, km, -1) == -1);
    got_s = sz_json_get_str(j, ks, dflt);
    assert(strcmp(sz_string_cstr(got_s), "hi") == 0);
    sz_release(got_s);
    keys = sz_json_keys(j);
    assert(sz_list_len(keys) == 3);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(keys)), "a") == 0);
    got = sz_json_get(j, ka);
    assert(sz_list_len(got) == 1);
    assert(sz_json_is_int((SzAdt *)sz_list_head(got)) == 1);
    assert(sz_json_int_or((SzAdt *)sz_list_head(got), 0) == 1);
    bgot = sz_json_get(j, kb);
    arr = sz_json_arr((SzAdt *)sz_list_head(bgot));
    assert(sz_list_len(arr) == 2);
    assert(sz_json_is_bool((SzAdt *)sz_list_head(arr)) == 1);
    assert(sz_json_bool_or((SzAdt *)sz_list_head(arr), 0) == 1);
    at1 = sz_json_at((SzAdt *)sz_list_head(bgot), 1);
    assert(sz_json_is_null((SzAdt *)sz_list_head(at1)) == 1);
    miss = sz_json_at(j, 0);
    assert(sz_list_is_empty(miss));
    merged = sz_json_merge(j, j);
    assert(sz_json_is_obj(merged) == 1);
    assert(sz_json_get_int(merged, ka, 0) == 1);
    sz_release(merged);
    sz_release(keys);
    sz_release(got);
    sz_release(bgot);
    sz_release(arr);
    sz_release(at1);
    sz_release(miss);
    sz_release(ka);
    sz_release(kb);
    sz_release(ks);
    sz_release(km);
    sz_release(dflt);
    sz_release(pr);
  }

  {
    SzAdt *pr = json_expect_ok("[1,2,3]");
    SzAdt *j = (SzAdt *)sz_adt_payload(pr);
    SzString *ka = sz_string_from_cstr("a");
    SzList *xs;
    SzList *one;
    SzList *oob;
    SzList *keys;
    SzList *got;
    assert(sz_json_is_arr(j) == 1);
    xs = sz_json_arr(j);
    assert(sz_list_len(xs) == 3);
    one = sz_json_at(j, 1);
    assert(sz_json_int_or((SzAdt *)sz_list_head(one), 0) == 2);
    oob = sz_json_at(j, 9);
    assert(sz_list_is_empty(oob));
    keys = sz_json_keys(j);
    assert(sz_list_is_empty(keys));
    got = sz_json_get(j, ka);
    assert(sz_list_is_empty(got));
    sz_release(xs);
    sz_release(one);
    sz_release(oob);
    sz_release(keys);
    sz_release(got);
    sz_release(ka);
    sz_release(pr);
  }

  {
    SzAdt *left_r = json_expect_ok("{\"a\":1,\"b\":2}");
    SzAdt *right_r = json_expect_ok("{\"b\":9,\"c\":3}");
    SzAdt *left = (SzAdt *)sz_adt_payload(left_r);
    SzAdt *right = (SzAdt *)sz_adt_payload(right_r);
    SzString *ka = sz_string_from_cstr("a");
    SzString *kb = sz_string_from_cstr("b");
    SzString *kc = sz_string_from_cstr("c");
    SzAdt *merged = sz_json_merge(left, right);
    SzList *pairs;
    SzList *asb;
    SzList *asi;
    SzList *ass;
    SzAdt *tb;
    SzAdt *ti;
    SzAdt *ts;
    SzAdt *tn;
    SzString *dflt;
    SzString *got;
    assert(sz_json_is_obj(merged) == 1);
    assert(sz_json_get_int(merged, ka, 0) == 1);
    assert(sz_json_get_int(merged, kb, 0) == 9);
    assert(sz_json_get_int(merged, kc, 0) == 3);
    assert(sz_json_get_bool(merged, ka, 1) == 1);
    pairs = sz_json_pairs(merged);
    assert(sz_list_len(pairs) == 3);
    tb = json_expect_ok("true");
    ti = json_expect_ok("4");
    ts = json_expect_ok("\"hi\"");
    tn = json_expect_ok("null");
    asb = sz_json_as_bool((SzAdt *)sz_adt_payload(tb));
    asi = sz_json_as_int((SzAdt *)sz_adt_payload(ti));
    ass = sz_json_as_str((SzAdt *)sz_adt_payload(ts));
    assert(sz_list_len(asb) == 1);
    assert(sz_json_bool_or((SzAdt *)sz_adt_payload(tb), 0) == 1);
    assert(sz_json_int_or((SzAdt *)sz_adt_payload(ti), 0) == 4);
    dflt = sz_string_from_cstr("z");
    got = sz_json_str_or((SzAdt *)sz_adt_payload(ts), dflt);
    assert(strcmp(sz_string_cstr(got), "hi") == 0);
    sz_release(got);
    got = sz_json_str_or((SzAdt *)sz_adt_payload(tn), dflt);
    assert(strcmp(sz_string_cstr(got), "z") == 0);
    sz_release(got);
    assert(sz_json_is_null((SzAdt *)sz_adt_payload(tn)) == 1);
    assert(sz_json_is_bool((SzAdt *)sz_adt_payload(tb)) == 1);
    assert(sz_json_is_int((SzAdt *)sz_adt_payload(ti)) == 1);
    assert(sz_json_is_str((SzAdt *)sz_adt_payload(ts)) == 1);
    sz_release(asb);
    sz_release(asi);
    sz_release(ass);
    sz_release(tb);
    sz_release(ti);
    sz_release(ts);
    sz_release(tn);
    sz_release(dflt);
    sz_release(pairs);
    sz_release(merged);
    sz_release(ka);
    sz_release(kb);
    sz_release(kc);
    sz_release(left_r);
    sz_release(right_r);
  }

  {
    SzAdt *pr = json_expect_ok("{\"a\":1,\"b\":2}");
    SzAdt *j = (SzAdt *)sz_adt_payload(pr);
    SzAdt *vr = json_expect_ok("9");
    SzAdt *v = (SzAdt *)sz_adt_payload(vr);
    SzAdt *nr = json_expect_ok("3");
    SzAdt *nv = (SzAdt *)sz_adt_payload(nr);
    SzAdt *nl = json_expect_ok("null");
    SzAdt *fr = json_expect_ok("1.5");
    SzAdt *fv = (SzAdt *)sz_adt_payload(fr);
    SzAdt *ar = json_expect_ok("[1,2,3]");
    SzAdt *arr = (SzAdt *)sz_adt_payload(ar);
    SzString *ka = sz_string_from_cstr("a");
    SzString *kb = sz_string_from_cstr("b");
    SzString *kc = sz_string_from_cstr("c");
    SzString *kx = sz_string_from_cstr("x");
    SzAdt *set_a = sz_json_set(j, ka, v);
    SzAdt *set_c = sz_json_set(j, kc, nv);
    SzAdt *removed = sz_json_remove(j, ka);
    SzAdt *drop_miss = sz_json_remove(j, kc);
    SzAdt *from_null = sz_json_set((SzAdt *)sz_adt_payload(nl), ka, v);
    SzAdt *app = sz_json_append(arr, nv);
    SzAdt *pre = sz_json_prepend(arr, nv);
    SzAdt *sat = sz_json_set_at(arr, 1, nv);
    SzAdt *dat = sz_json_drop_at(arr, 1);
    SzAdt *sat_oob = sz_json_set_at(arr, 9, nv);
    SzAdt *dat_oob = sz_json_drop_at(arr, 9);
    SzAdt *app_null = sz_json_append((SzAdt *)sz_adt_payload(nl), nv);
    SzList *app_xs;
    SzList *app_at;
    SzList *pre_xs;
    SzList *pre_at;
    SzList *sat_at;
    SzList *dat_xs;
    SzList *dat_at;
    SzList *null_xs;
    assert(sz_json_get_int(set_a, ka, 0) == 9);
    assert(sz_json_get_int(set_a, kb, 0) == 2);
    assert(sz_json_get_int(set_c, kc, 0) == 3);
    assert(sz_json_get_int(set_c, ka, 0) == 1);
    assert(sz_json_has(removed, ka) == 0);
    assert(sz_json_get_int(removed, kb, 0) == 2);
    assert(sz_json_get_int(drop_miss, ka, 0) == 1);
    assert(sz_json_is_obj(from_null) == 1);
    assert(sz_json_get_int(from_null, ka, 0) == 9);
    app_xs = sz_json_arr(app);
    app_at = sz_json_at(app, 3);
    pre_xs = sz_json_arr(pre);
    pre_at = sz_json_at(pre, 0);
    sat_at = sz_json_at(sat, 1);
    dat_xs = sz_json_arr(dat);
    dat_at = sz_json_at(dat, 1);
    null_xs = sz_json_arr(app_null);
    assert(sz_list_len(app_xs) == 4);
    assert(sz_json_int_or((SzAdt *)sz_list_head(app_at), 0) == 3);
    assert(sz_list_len(pre_xs) == 4);
    assert(sz_json_int_or((SzAdt *)sz_list_head(pre_at), 0) == 3);
    assert(sz_json_int_or((SzAdt *)sz_list_head(sat_at), 0) == 3);
    assert(sz_list_len(dat_xs) == 2);
    assert(sz_json_int_or((SzAdt *)sz_list_head(dat_at), 0) == 3);
    assert(sat_oob == arr);
    assert(dat_oob == arr);
    assert(sz_json_is_arr(app_null) == 1);
    assert(sz_list_len(null_xs) == 1);
    assert(sz_json_float_or(fv, 0.0) > 1.4 && sz_json_float_or(fv, 0.0) < 1.6);
    assert(sz_json_get_float(j, kx, 2.5) > 2.4 && sz_json_get_float(j, kx, 2.5) < 2.6);
    sz_release(app_xs);
    sz_release(app_at);
    sz_release(pre_xs);
    sz_release(pre_at);
    sz_release(sat_at);
    sz_release(dat_xs);
    sz_release(dat_at);
    sz_release(null_xs);
    sz_release(from_null);
    sz_release(set_a);
    sz_release(set_c);
    sz_release(removed);
    sz_release(drop_miss);
    sz_release(app);
    sz_release(pre);
    sz_release(sat);
    sz_release(dat);
    sz_release(sat_oob);
    sz_release(dat_oob);
    sz_release(app_null);
    sz_release(ka);
    sz_release(kb);
    sz_release(kc);
    sz_release(kx);
    sz_release(pr);
    sz_release(vr);
    sz_release(nr);
    sz_release(nl);
    sz_release(fr);
    sz_release(ar);
  }

  /* isFloat is tag-strict. getInt / getFloat coerce JSON numbers. */
  {
    SzAdt *fr = json_expect_ok("1.5");
    SzAdt *ir = json_expect_ok("1");
    SzAdt *f = (SzAdt *)sz_adt_payload(fr);
    SzAdt *n = (SzAdt *)sz_adt_payload(ir);
    SzAdt *o10 = json_expect_ok("{\"n\":1.0}");
    SzAdt *oe2 = json_expect_ok("{\"n\":1e2}");
    SzAdt *oi = json_expect_ok("{\"n\":1}");
    SzAdt *o15 = json_expect_ok("{\"n\":1.5}");
    SzString *kn = sz_string_from_cstr("n");
    SzList *as_i = sz_json_as_int(f);
    SzList *as_f = sz_json_as_float(n);
    double gf;
    assert(sz_json_is_float(f) == 1);
    assert(sz_json_is_float(n) == 0);
    assert(sz_json_is_int(n) == 1);
    assert(sz_json_is_int(f) == 0);
    assert(sz_list_is_empty(as_i));
    assert(sz_list_is_empty(as_f));
    assert(sz_json_get_int((SzAdt *)sz_adt_payload(o10), kn, -1) == 1);
    assert(sz_json_get_int((SzAdt *)sz_adt_payload(oe2), kn, -1) == 100);
    gf = sz_json_get_float((SzAdt *)sz_adt_payload(oi), kn, -1.0);
    assert(gf > 0.9 && gf < 1.1);
    assert(sz_json_get_int((SzAdt *)sz_adt_payload(o15), kn, -1) == -1);
    sz_release(as_i);
    sz_release(as_f);
    sz_release(kn);
    sz_release(fr);
    sz_release(ir);
    sz_release(o10);
    sz_release(oe2);
    sz_release(oi);
    sz_release(o15);
  }

  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzAdt *pr = json_expect_ok("[1,true,null]");
      SzAdt *sr = sz_json_stringify((SzAdt *)sz_adt_payload(pr));
      assert(sz_adt_tag(sr) == 1);
      sz_release(pr);
      sz_release(sr);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzAdt *pr = json_expect_ok("{\"a\":1,\"b\":[true]}");
      SzAdt *j = (SzAdt *)sz_adt_payload(pr);
      SzString *ka = sz_string_from_cstr("a");
      SzList *keys = sz_json_keys(j);
      SzList *got = sz_json_get(j, ka);
      SzAdt *merged = sz_json_merge(j, j);
      sz_release(keys);
      sz_release(got);
      sz_release(merged);
      sz_release(ka);
      sz_release(pr);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzAdt *pr = json_expect_ok("{\"a\":1}");
      SzAdt *j = (SzAdt *)sz_adt_payload(pr);
      SzAdt *vr = json_expect_ok("2");
      SzAdt *v = (SzAdt *)sz_adt_payload(vr);
      SzAdt *ar = json_expect_ok("[1]");
      SzAdt *arr = (SzAdt *)sz_adt_payload(ar);
      SzString *ka = sz_string_from_cstr("a");
      SzString *kb = sz_string_from_cstr("b");
      SzAdt *set = sz_json_set(j, kb, v);
      SzAdt *rem = sz_json_remove(j, ka);
      SzAdt *app = sz_json_append(arr, v);
      SzAdt *pre = sz_json_prepend(arr, v);
      SzAdt *sat = sz_json_set_at(arr, 0, v);
      SzAdt *dat = sz_json_drop_at(arr, 0);
      sz_release(set);
      sz_release(rem);
      sz_release(app);
      sz_release(pre);
      sz_release(sat);
      sz_release(dat);
      sz_release(ka);
      sz_release(kb);
      sz_release(pr);
      sz_release(vr);
      sz_release(ar);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    sz_alloc_stats(&base_bytes, &base_count);
    json_expect_err("{");
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Stream - emit / eval / concat / evalMap / map / take / drop / filter / compileToList / drain */
  {
    SzList *xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    SzStream *s = sz_stream_concat(
        sz_stream_evalmap(sz_stream_emits(xs), stream_bang, NULL),
        sz_stream_eval(pure_drop(sz_string_from_cstr("c"))));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    SzString *    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a!,b!,c") == 0);

    r = sz_io_unsafe_run(sz_stream_drain(sz_stream_emit(sz_string_from_cstr("d"))));
    assert(r.ok);

    /* A shared compile node reruns: each run builds a fresh pull graph. */
    xs = sz_list_cons(sz_string_from_cstr("a"),
                      sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    {
      SzIo *once = sz_stream_compile_to_list(
          sz_stream_evalmap(sz_stream_emits(xs), stream_bang, NULL));
      SzIo *twice = sz_io_repeat_n(2, once);
      r = sz_io_unsafe_run(twice);
      assert(r.ok);
      joined = test_list_join((SzList *)r.value, ",");
      assert(strcmp(sz_string_cstr(joined), "a!,b!") == 0);
      r = sz_io_unsafe_run(once);
      assert(r.ok);
      joined = test_list_join((SzList *)r.value, ",");
      assert(strcmp(sz_string_cstr(joined), "a!,b!") == 0);
    }

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("b"),
                     sz_list_cons(sz_string_from_cstr("c"), sz_list_nil())));
    r = sz_io_unsafe_run(
        sz_stream_compile_to_list(sz_stream_take(sz_stream_emits(xs), 2)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a,b") == 0);

    delay_calls = 0;
    s = sz_stream_take(
        sz_stream_concat(sz_stream_eval(sz_io_delay(take_hit, (void *)"a")),
                         sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
        1);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a") == 0);
    assert(delay_calls == 1);

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("b"),
                     sz_list_cons(sz_string_from_cstr("c"), sz_list_nil())));
    r = sz_io_unsafe_run(
        sz_stream_compile_to_list(sz_stream_drop(sz_stream_emits(xs), 1)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "b,c") == 0);

    delay_calls = 0;
    s = sz_stream_drop(
        sz_stream_concat(sz_stream_eval(sz_io_delay(take_hit, (void *)"a")),
                         sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
        1);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "b") == 0);
    assert(delay_calls == 2);

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr(""),
                     sz_list_cons(sz_string_from_cstr("b"), sz_list_nil())));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_filter(sz_stream_emits(xs), stream_nonempty, NULL)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a,b") == 0);

    delay_calls = 0;
    s = sz_stream_filter(
        sz_stream_concat(
            sz_stream_concat(sz_stream_eval(sz_io_delay(take_hit, (void *)"a")),
                             sz_stream_eval(sz_io_delay(take_hit, (void *)""))),
            sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
        stream_nonempty, NULL);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a,b") == 0);
    assert(delay_calls == 3);

    delay_calls = 0;
    s = sz_stream_take(
        sz_stream_filter(
            sz_stream_concat(
                sz_stream_concat(
                    sz_stream_eval(sz_io_delay(take_hit, (void *)"a")),
                    sz_stream_eval(sz_io_delay(take_hit, (void *)""))),
                sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
            stream_nonempty, NULL),
        1);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a") == 0);
    assert(delay_calls == 1);

    /* Cursor pulls: filter over a mapped eval chain runs each effect once. */
    delay_calls = 0;
    s = sz_stream_filter(
        sz_stream_map(
            sz_stream_concat(
                sz_stream_concat(
                    sz_stream_eval(sz_io_delay(take_hit, (void *)"a")),
                    sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
                sz_stream_eval(sz_io_delay(take_hit, (void *)"c"))),
            stream_bang_sync, NULL),
        stream_nonempty, NULL);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a!,b!,c!") == 0);
    assert(delay_calls == 3);

    /* takeWhile stops at the failing item. Later effects do not run. */
    delay_calls = 0;
    s = sz_stream_takewhile(
        sz_stream_map(
            sz_stream_concat(
                sz_stream_concat(
                    sz_stream_eval(sz_io_delay(take_hit, (void *)"a")),
                    sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
                sz_stream_eval(sz_io_delay(take_hit, (void *)"c"))),
            stream_bang_sync, NULL),
        stream_str_is_not, (void *)"b!");
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a!") == 0);
    assert(delay_calls == 2);

    /* find stops at the match. Later effects do not run. */
    delay_calls = 0;
    s = sz_stream_find(
        sz_stream_map(
            sz_stream_concat(
                sz_stream_concat(
                    sz_stream_eval(sz_io_delay(take_hit, (void *)"a")),
                    sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
                sz_stream_eval(sz_io_delay(take_hit, (void *)"c"))),
            stream_bang_sync, NULL),
        stream_str_is, (void *)"b!");
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "b!") == 0);
    assert(delay_calls == 2);

    /* dropWhile under take: the kept item past the prefix survives. */
    delay_calls = 0;
    s = sz_stream_take(
        sz_stream_dropwhile(
            sz_stream_map(
                sz_stream_concat(
                    sz_stream_concat(
                        sz_stream_eval(sz_io_delay(take_hit, (void *)"a")),
                        sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
                    sz_stream_eval(sz_io_delay(take_hit, (void *)"c"))),
                stream_bang_sync, NULL),
            stream_str_is, (void *)"a!"),
        1);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "b!") == 0);
    assert(delay_calls == 2);

    /* forall short-circuits. Each effect runs once. */
    delay_calls = 0;
    r = sz_io_unsafe_run(sz_stream_forall(
        sz_stream_map(
            sz_stream_concat(
                sz_stream_concat(
                    sz_stream_eval(sz_io_delay(take_hit, (void *)"a")),
                    sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
                sz_stream_eval(sz_io_delay(take_hit, (void *)"c"))),
            stream_bang_sync, NULL),
        stream_str_is, (void *)"a!"));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);
    assert(delay_calls == 2);

    {
      SzList *nums = sz_list_cons(
          sz_box_i64(1),
          sz_list_cons(sz_box_i64(2),
                       sz_list_cons(sz_box_i64(3),
                                    sz_list_cons(sz_box_i64(4), sz_list_nil()))));
      r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_filter(
          sz_stream_take(sz_stream_emits(nums), 2), stream_even_i64, NULL)));
      assert(r.ok);
      assert(sz_list_len((SzList *)r.value) == 1);
      assert(sz_unbox_i64(sz_list_head((SzList *)r.value)) == 2);
    }

    {
      SzList *nums = sz_list_cons(
          sz_box_i64(0),
          sz_list_cons(sz_box_i64(0),
                       sz_list_cons(sz_box_i64(1), sz_list_nil())));
      r = sz_io_unsafe_run(sz_stream_exists(
          sz_stream_take(sz_stream_emits(nums), 2), stream_eq1_i64, NULL));
      assert(r.ok);
      assert(sz_unbox_i64(r.value) == 0);
    }

    {
      SzList *cs = sz_list_cons(
          sz_string_from_cstr("a"),
          sz_list_cons(sz_string_from_cstr("b"),
                       sz_list_cons(sz_string_from_cstr("c"), sz_list_nil())));
      r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_flatmap(
          sz_stream_take(sz_stream_emits(cs), 2), stream_dup, NULL)));
      assert(r.ok);
      joined = test_list_join((SzList *)r.value, ",");
      assert(strcmp(sz_string_cstr(joined), "a,a,b,b") == 0);
    }

    r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_take(
        sz_stream_filter(sz_stream_range(0, 100), stream_gt5_i64, NULL), 1)));
    assert(r.ok);
    assert(sz_list_len((SzList *)r.value) == 1);
    assert(sz_unbox_i64(sz_list_head((SzList *)r.value)) == 6);

    r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_take(
        sz_stream_filter(sz_stream_map(sz_stream_range(0, 100), stream_inc, NULL),
                         stream_gt5_i64, NULL),
        1)));
    assert(r.ok);
    assert(sz_list_len((SzList *)r.value) == 1);
    assert(sz_unbox_i64(sz_list_head((SzList *)r.value)) == 6);

    r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_take(
        sz_stream_dropwhile(sz_stream_range(0, 1000000), stream_pred_false,
                            NULL),
        1)));
    assert(r.ok);
    assert(sz_list_len((SzList *)r.value) == 1);
    assert(sz_unbox_i64(sz_list_head((SzList *)r.value)) == 0);

    iterate_calls = 0;
    r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_take(
        sz_stream_dropwhile(
            sz_stream_map(sz_stream_range(0, 1000000), stream_inc_count, NULL),
            stream_pred_false, NULL),
        1)));
    assert(r.ok);
    assert(sz_list_len((SzList *)r.value) == 1);
    assert(iterate_calls == 1);

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_map(sz_stream_emits(xs), stream_bang_sync, NULL)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a!,b!") == 0);

    delay_calls = 0;
    s = sz_stream_take(
        sz_stream_map(
            sz_stream_concat(sz_stream_eval(sz_io_delay(take_hit, (void *)"a")),
                             sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
            stream_bang_sync, NULL),
        1);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a!") == 0);
    assert(delay_calls == 1);

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("b"),
                     sz_list_cons(sz_string_from_cstr(""),
                                  sz_list_cons(sz_string_from_cstr("c"),
                                               sz_list_nil()))));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_takewhile(sz_stream_emits(xs), stream_nonempty, NULL)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a,b") == 0);

    delay_calls = 0;
    s = sz_stream_takewhile(
        sz_stream_concat(
            sz_stream_concat(sz_stream_eval(sz_io_delay(take_hit, (void *)"a")),
                             sz_stream_eval(sz_io_delay(take_hit, (void *)""))),
            sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
        stream_nonempty, NULL);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a") == 0);
    assert(delay_calls == 2);

    xs = sz_list_cons(
        sz_string_from_cstr(""),
        sz_list_cons(sz_string_from_cstr(""),
                     sz_list_cons(sz_string_from_cstr("a"),
                                  sz_list_cons(sz_string_from_cstr("b"),
                                               sz_list_nil()))));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_dropwhile(sz_stream_emits(xs), stream_empty, NULL)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a,b") == 0);

    delay_calls = 0;
    s = sz_stream_dropwhile(
        sz_stream_concat(
            sz_stream_concat(sz_stream_eval(sz_io_delay(take_hit, (void *)"")),
                             sz_stream_eval(sz_io_delay(take_hit, (void *)""))),
            sz_stream_eval(sz_io_delay(take_hit, (void *)"a"))),
        stream_empty, NULL);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a") == 0);
    assert(delay_calls == 3);

    delay_calls = 0;
    s = sz_stream_take(
        sz_stream_dropwhile(
            sz_stream_concat(
                sz_stream_concat(
                    sz_stream_eval(sz_io_delay(take_hit, (void *)"")),
                    sz_stream_eval(sz_io_delay(take_hit, (void *)"a"))),
                sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
            stream_empty, NULL),
        1);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a") == 0);
    assert(delay_calls == 2);

    xs = sz_list_cons(
        sz_string_from_cstr(""),
        sz_list_cons(sz_string_from_cstr("a"),
                     sz_list_cons(sz_string_from_cstr("b"), sz_list_nil())));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_find(sz_stream_emits(xs), stream_nonempty, NULL)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a") == 0);

    xs = sz_list_cons(sz_string_from_cstr(""),
                      sz_list_cons(sz_string_from_cstr("a"), sz_list_nil()));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_find(sz_stream_emits(xs), stream_empty, NULL)));
    assert(r.ok);
    assert(sz_list_len((SzList *)r.value) == 1);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head((SzList *)r.value)),
                  "") == 0);

    xs = sz_list_cons(sz_string_from_cstr("a"),
                      sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_find(sz_stream_emits(xs), stream_empty, NULL)));
    assert(r.ok);
    assert(sz_list_len((SzList *)r.value) == 0);

    delay_calls = 0;
    s = sz_stream_find(
        sz_stream_concat(
            sz_stream_concat(sz_stream_eval(sz_io_delay(take_hit, (void *)"")),
                             sz_stream_eval(sz_io_delay(take_hit, (void *)"a"))),
            sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
        stream_nonempty, NULL);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a") == 0);
    assert(delay_calls == 2);

    delay_calls = 0;
    r = sz_io_unsafe_run(sz_stream_exists(
        sz_stream_concat(
            sz_stream_concat(sz_stream_eval(sz_io_delay(take_hit, (void *)"")),
                             sz_stream_eval(sz_io_delay(take_hit, (void *)"a"))),
            sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
        stream_nonempty, NULL));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 1);
    assert(delay_calls == 2);

    delay_calls = 0;
    r = sz_io_unsafe_run(sz_stream_exists(
        sz_stream_concat(sz_stream_eval(sz_io_delay(take_hit, (void *)"")),
                         sz_stream_eval(sz_io_delay(take_hit, (void *)""))),
        stream_nonempty, NULL));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);
    assert(delay_calls == 2);

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_zip_with_index(sz_stream_emits(xs))));
    assert(r.ok);
    assert(sz_list_len((SzList *)r.value) == 2);
    {
      SzPair *pair = (SzPair *)sz_list_head((SzList *)r.value);
      assert(sz_unbox_i64(pair->left) == 0);
      assert(strcmp(sz_string_cstr((SzString *)pair->right), "a") == 0);
    }

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_intersperse(sz_stream_emits(xs), sz_string_from_cstr("|"))));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a,|,b") == 0);

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("b"),
                     sz_list_cons(sz_string_from_cstr("c"), sz_list_nil())));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_grouped(sz_stream_emits(xs), 2)));
    assert(r.ok);
    assert(sz_list_len((SzList *)r.value) == 2);
    joined = test_list_join((SzList *)sz_list_head((SzList *)r.value), "");
    assert(strcmp(sz_string_cstr(joined), "ab") == 0);

    /* A group count above the signed 64-bit range still returns the short input. */
    r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_take(
        sz_stream_grouped(sz_stream_emits(xs), INT64_C(4611686018427387904)),
        4)));
    assert(r.ok);
    assert(sz_list_len((SzList *)r.value) == 1);
    joined = test_list_join((SzList *)sz_list_head((SzList *)r.value), "");
    assert(strcmp(sz_string_cstr(joined), "abc") == 0);

    /* A sliding window limit at the top of the signed range still returns each window. */
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_take(sz_stream_sliding(sz_stream_emits(xs), 2), INT64_MAX)));
    assert(r.ok);
    assert(sz_list_len((SzList *)r.value) == 2);

    r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_range(3, 6)));
    assert(r.ok);
    assert(sz_list_len((SzList *)r.value) == 3);
    assert(sz_unbox_i64(sz_list_head((SzList *)r.value)) == 3);

    {
      size_t base_bytes = 0, base_count = 0;
      size_t live_bytes = 0, live_count = 0;
      SzStream *rng;
      sz_alloc_stats(&base_bytes, &base_count);
      rng = sz_stream_range(0, 1000000);
      sz_alloc_stats(&live_bytes, &live_count);
      assert(live_count - base_count <= 4);
      r = sz_io_unsafe_run(
          sz_stream_compile_to_list(sz_stream_take(rng, 1)));
      assert(r.ok);
      assert(sz_list_len((SzList *)r.value) == 1);
      assert(sz_unbox_i64(sz_list_head((SzList *)r.value)) == 0);
      sz_release(rng);
    }

    xs = sz_list_cons(sz_string_from_cstr("x"), sz_list_nil());
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_repeat_n(sz_stream_emits(xs), 3)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "x,x,x") == 0);

    {
      SzList *as = sz_list_cons(
          sz_string_from_cstr("a"),
          sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
      SzList *bs = sz_list_cons(
          sz_string_from_cstr("1"),
          sz_list_cons(sz_string_from_cstr("2"),
                       sz_list_cons(sz_string_from_cstr("3"), sz_list_nil())));
      r = sz_io_unsafe_run(sz_stream_compile_to_list(
          sz_stream_zip(sz_stream_emits(as), sz_stream_emits(bs))));
      assert(r.ok);
      assert(sz_list_len((SzList *)r.value) == 2);
    }

    {
      SzList *as = sz_list_cons(
          sz_string_from_cstr("a"),
          sz_list_cons(sz_string_from_cstr("c"), sz_list_nil()));
      SzList *bs = sz_list_cons(sz_string_from_cstr("b"), sz_list_nil());
      r = sz_io_unsafe_run(sz_stream_compile_to_list(
          sz_stream_interleave(sz_stream_emits(as), sz_stream_emits(bs))));
      assert(r.ok);
      joined = test_list_join((SzList *)r.value, ",");
      assert(strcmp(sz_string_cstr(joined), "a,b,c") == 0);
    }

    {
      SzList *as = sz_list_cons(
          sz_string_from_cstr("a"),
          sz_list_cons(sz_string_from_cstr("c"), sz_list_nil()));
      SzList *bs = sz_list_cons(
          sz_string_from_cstr("b"),
          sz_list_cons(sz_string_from_cstr("d"),
                       sz_list_cons(sz_string_from_cstr("e"), sz_list_nil())));
      r = sz_io_unsafe_run(sz_stream_compile_to_list(
          sz_stream_interleave(sz_stream_emits(as), sz_stream_emits(bs))));
      assert(r.ok);
      joined = test_list_join((SzList *)r.value, ",");
      assert(strcmp(sz_string_cstr(joined), "a,b,c,d,e") == 0);
    }

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_flatmap(sz_stream_emits(xs), stream_dup, NULL)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a,a,b,b") == 0);

    {
      SzList *nested = sz_list_cons(
          sz_list_cons(sz_string_from_cstr("a"),
                       sz_list_cons(sz_string_from_cstr("b"), sz_list_nil())),
          sz_list_cons(sz_list_cons(sz_string_from_cstr("c"), sz_list_nil()),
                       sz_list_nil()));
      r = sz_io_unsafe_run(sz_stream_compile_to_list(
          sz_stream_flatten(sz_stream_emits(nested))));
      assert(r.ok);
      joined = test_list_join((SzList *)r.value, ",");
      assert(strcmp(sz_string_cstr(joined), "a,b,c") == 0);
    }

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("a"),
                     sz_list_cons(sz_string_from_cstr("b"), sz_list_nil())));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_changes(sz_stream_emits(xs))));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a,b") == 0);

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_scan(
        sz_stream_emits(xs), sz_string_from_cstr(""), stream_scan_concat,
        NULL)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), ",a,ab") == 0);

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    r = sz_io_unsafe_run(sz_stream_fold(sz_stream_emits(xs),
                                       sz_string_from_cstr(""),
                                       stream_fold_concat, NULL));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "ab") == 0);

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    r = sz_io_unsafe_run(
        sz_stream_forall(sz_stream_emits(xs), stream_nonempty, NULL));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 1);
    r = sz_io_unsafe_run(sz_stream_forall(
        sz_stream_emits(sz_list_cons(sz_string_from_cstr(""), sz_list_nil())),
        stream_nonempty, NULL));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);

    delay_calls = 0;
    r = sz_io_unsafe_run(sz_stream_forall(
        sz_stream_concat(sz_stream_eval(sz_io_delay(take_hit, (void *)"")),
                         sz_stream_eval(sz_io_delay(take_hit, (void *)"a"))),
        stream_nonempty, NULL));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);
    assert(delay_calls == 1);

    r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_range(5, 5)));
    assert(r.ok);
    assert(sz_list_is_empty((SzList *)r.value));

    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_repeat_n(sz_stream_emit(sz_string_from_cstr("x")), 0)));
    assert(r.ok);
    assert(sz_list_is_empty((SzList *)r.value));

    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_grouped(sz_stream_emits(sz_list_nil()), 2)));
    assert(r.ok);
    assert(sz_list_is_empty((SzList *)r.value));

    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_grouped(sz_stream_emit(sz_string_from_cstr("a")), 0)));
    assert(r.ok);
    assert(sz_list_is_empty((SzList *)r.value));

    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_zip(sz_stream_nil(), sz_stream_emit(sz_string_from_cstr("a")))));
    assert(r.ok);
    assert(sz_list_is_empty((SzList *)r.value));

    r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_interleave(
        sz_stream_nil(), sz_stream_emit(sz_string_from_cstr("a")))));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a") == 0);

    r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_interleave(
        sz_stream_emit(sz_string_from_cstr("a")), sz_stream_nil())));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a") == 0);

    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_take(sz_stream_interleave(sz_stream_emits(sz_list_cons(
                                               sz_string_from_cstr("a"),
                                               sz_list_cons(sz_string_from_cstr("c"),
                                                            sz_list_nil()))),
                                           sz_stream_emits(sz_list_cons(
                                               sz_string_from_cstr("b"),
                                               sz_list_cons(sz_string_from_cstr("d"),
                                                            sz_list_nil())))),
                       3)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a,b,c") == 0);

    r = sz_io_unsafe_run(sz_stream_fold(sz_stream_nil(), sz_string_from_cstr("z"),
                                       stream_fold_concat, NULL));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "z") == 0);

    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_scan(sz_stream_nil(), sz_string_from_cstr("z"),
                       stream_scan_concat, NULL)));
    assert(r.ok);
    assert(sz_list_len((SzList *)r.value) == 1);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head((SzList *)r.value)),
                  "z") == 0);

    r = sz_io_unsafe_run(
        sz_stream_forall(sz_stream_nil(), stream_nonempty, NULL));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 1);

    xs = sz_list_cons(
        sz_string_from_cstr(""),
        sz_list_cons(sz_string_from_cstr("a"),
                     sz_list_cons(sz_string_from_cstr("b"), sz_list_nil())));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_filter_not(sz_stream_emits(xs), stream_empty, NULL)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a,b") == 0);

    delay_calls = 0;
    s = sz_stream_take(
        sz_stream_filter_not(
            sz_stream_concat(sz_stream_eval(sz_io_delay(take_hit, (void *)"")),
                             sz_stream_eval(sz_io_delay(take_hit, (void *)"a"))),
            stream_empty, NULL),
        1);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a") == 0);
    assert(delay_calls == 2);

    delay_calls = 0;
    s = sz_stream_take(
        sz_stream_map_concat(
            sz_stream_concat(sz_stream_eval(sz_io_delay(take_hit, (void *)"")),
                             sz_stream_eval(sz_io_delay(take_hit, (void *)"a"))),
            stream_list_keep, NULL),
        1);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a") == 0);
    assert(delay_calls == 2);

    delay_calls = 0;
    s = sz_stream_take(
        sz_stream_flatmap(
            sz_stream_concat(sz_stream_eval(sz_io_delay(take_hit, (void *)"")),
                             sz_stream_eval(sz_io_delay(take_hit, (void *)"a"))),
            stream_emit_keep, NULL),
        1);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a") == 0);
    assert(delay_calls == 2);

    delay_calls = 0;
    s = sz_stream_take(
        sz_stream_changes(sz_stream_concat(
            sz_stream_concat(sz_stream_eval(sz_io_delay(take_hit, (void *)"a")),
                             sz_stream_eval(sz_io_delay(take_hit, (void *)"a"))),
            sz_stream_eval(sz_io_delay(take_hit, (void *)"b")))),
        2);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a,b") == 0);
    assert(delay_calls == 3);

    delay_calls = 0;
    s = sz_stream_take(
        sz_stream_filter(
            sz_stream_evalmap(
                sz_stream_concat(
                    sz_stream_eval(sz_io_delay(take_hit, (void *)"a")),
                    sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
                stream_bang, NULL),
            stream_nonempty, NULL),
        1);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a!") == 0);
    assert(delay_calls == 1);

    delay_calls = 0;
    s = sz_stream_take(
        sz_stream_interleave(sz_stream_eval(sz_io_delay(take_hit, (void *)"a")),
                             sz_stream_eval(sz_io_delay(take_hit, (void *)"b"))),
        1);
    r = sz_io_unsafe_run(sz_stream_compile_to_list(s));
    assert(r.ok);
    assert(delay_calls == 2);

    xs = sz_list_cons(sz_string_from_cstr("a"),
                      sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_map_concat(sz_stream_emits(xs), stream_list_dup, NULL)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a,a,b,b") == 0);

    {
      SzList *as = sz_list_cons(sz_string_from_cstr("a"),
                               sz_list_cons(sz_string_from_cstr("b"),
                                            sz_list_nil()));
      SzList *bs = sz_list_cons(sz_string_from_cstr("1"),
                               sz_list_cons(sz_string_from_cstr("2"),
                                            sz_list_nil()));
      r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_zip_with(
          sz_stream_emits(as), sz_stream_emits(bs), stream_zip_concat, NULL)));
      assert(r.ok);
      joined = test_list_join((SzList *)r.value, ",");
      assert(strcmp(sz_string_cstr(joined), "a1,b2") == 0);
    }

    {
      SzList *as = sz_list_cons(sz_string_from_cstr("a"), sz_list_nil());
      SzList *bs = sz_list_cons(
          sz_string_from_cstr("1"),
          sz_list_cons(sz_string_from_cstr("2"), sz_list_nil()));
      SzString *pa = sz_string_from_cstr("x");
      SzString *pb = sz_string_from_cstr("y");
      r = sz_io_unsafe_run(sz_stream_compile_to_list(
          sz_stream_zip_all(sz_stream_emits(as), sz_stream_emits(bs), pa, pb)));
      assert(r.ok);
      assert(sz_list_len((SzList *)r.value) == 2);
    }

    r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_or_else(
        sz_stream_nil(), sz_stream_emit(sz_string_from_cstr("z")))));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "z") == 0);

    r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_or_else(
        sz_stream_emit(sz_string_from_cstr("a")),
        sz_stream_emit(sz_string_from_cstr("z")))));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a") == 0);

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("b"),
                     sz_list_cons(sz_string_from_cstr("c"), sz_list_nil())));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_sliding(sz_stream_emits(xs), 2)));
    assert(r.ok);
    assert(sz_list_len((SzList *)r.value) == 2);

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("b"),
                     sz_list_cons(sz_string_from_cstr("c"), sz_list_nil())));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_take_right(sz_stream_emits(xs), 2)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "b,c") == 0);

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr("b"),
                     sz_list_cons(sz_string_from_cstr("c"), sz_list_nil())));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_drop_right(sz_stream_emits(xs), 1)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a,b") == 0);

    xs = sz_list_cons(
        sz_string_from_cstr("a"),
        sz_list_cons(sz_string_from_cstr(""),
                     sz_list_cons(sz_string_from_cstr("b"), sz_list_nil())));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_find_last(sz_stream_emits(xs), stream_nonempty, NULL)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "b") == 0);

    tap_n = 0;
    xs = sz_list_cons(sz_string_from_cstr("a"),
                      sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_evaltap(sz_stream_emits(xs), stream_tap_count, NULL)));
    assert(r.ok);
    joined = test_list_join((SzList *)r.value, ",");
    assert(strcmp(sz_string_cstr(joined), "a,b") == 0);
    assert(tap_n == 2);

    {
      void *z = sz_box_i64(0);
      r = sz_io_unsafe_run(
          sz_stream_compile_to_list(sz_stream_iterate(z, 4, stream_inc, NULL)));
      assert(r.ok);
      assert(sz_list_len((SzList *)r.value) == 4);
      assert(sz_unbox_i64(sz_list_head((SzList *)r.value)) == 0);
    }

    iterate_calls = 0;
    r = sz_io_unsafe_run(sz_stream_compile_to_list(sz_stream_take(
        sz_stream_iterate(sz_box_i64(0), 100, stream_inc_count, NULL), 1)));
    assert(r.ok);
    assert(sz_list_len((SzList *)r.value) == 1);
    assert(sz_unbox_i64(sz_list_head((SzList *)r.value)) == 0);
    assert(iterate_calls == 0);

    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_iterate(sz_box_i64(0), 0, stream_inc, NULL)));
    assert(r.ok);
    assert(sz_list_is_empty((SzList *)r.value));

    {
      void *z = sz_box_i64(0);
      r = sz_io_unsafe_run(sz_stream_compile_to_list(
          sz_stream_unfold(z, stream_unfold_step, NULL)));
      assert(r.ok);
      assert(sz_list_len((SzList *)r.value) == 3);
      assert(sz_unbox_i64(sz_list_head((SzList *)r.value)) == 0);
    }

    xs = sz_list_cons(sz_string_from_cstr("a"),
                      sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    r = sz_io_unsafe_run(sz_stream_head(sz_stream_emits(xs)));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "a") == 0);

    r = sz_io_unsafe_run(sz_stream_head(sz_stream_nil()));
    assert(!r.ok);

    delay_calls = 0;
    r = sz_io_unsafe_run(sz_stream_head(sz_stream_concat(
        sz_stream_eval(sz_io_delay(take_hit, (void *)"a")),
        sz_stream_eval(sz_io_delay(take_hit, (void *)"b")))));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "a") == 0);
    assert(delay_calls == 1);

    xs = sz_list_cons(sz_string_from_cstr("a"),
                      sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    r = sz_io_unsafe_run(sz_stream_last(sz_stream_emits(xs)));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "b") == 0);

    r = sz_io_unsafe_run(sz_stream_last(sz_stream_nil()));
    assert(!r.ok);

    xs = sz_list_cons(sz_string_from_cstr("a"),
                      sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    r = sz_io_unsafe_run(sz_stream_count(sz_stream_emits(xs)));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 2);

    r = sz_io_unsafe_run(sz_stream_count(sz_stream_nil()));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);

    xs = sz_list_cons(sz_string_from_cstr(""),
                      sz_list_cons(sz_string_from_cstr(""), sz_list_nil()));
    r = sz_io_unsafe_run(
        sz_stream_none(sz_stream_emits(xs), stream_nonempty, NULL));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 1);

    xs = sz_list_cons(sz_string_from_cstr(""),
                      sz_list_cons(sz_string_from_cstr("a"), sz_list_nil()));
    r = sz_io_unsafe_run(
        sz_stream_none(sz_stream_emits(xs), stream_nonempty, NULL));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);

    r = sz_io_unsafe_run(sz_stream_compile_to_list(
        sz_stream_changes(sz_stream_emit(sz_string_from_cstr("a")))));
    assert(r.ok);
    assert(sz_list_len((SzList *)r.value) == 1);

    {
      int64_t live = -1;
      int64_t ready = -1;
      int64_t parked = -1;
      int64_t done = -1;
      sz_fiber_census(&live, &ready, &parked, &done);
      assert(live == 0);
      assert(ready == 0);
      assert(parked == 0);
      assert(done == 0);
    }

    {
      size_t base_bytes = 0, base_count = 0;
      size_t live_bytes = 0, live_count = 0;
      SzString *a;
      SzString *b;
      SzString *empty;
      SzList *ys;
      SzList *tail;
      SzList *mid;
      SzStream *st;
      SzIo *fail;

      sz_alloc_stats(&base_bytes, &base_count);
      a = sz_string_from_cstr("a");
      st = sz_stream_emit(a);
      sz_release(a);
      r = sz_io_unsafe_run(sz_stream_compile_to_list(st));
      assert(r.ok);
      sz_release(r.value);
      sz_release(st);
      sz_alloc_stats(&live_bytes, &live_count);
      assert(live_count == base_count);
      assert(live_bytes == base_bytes);

      sz_alloc_stats(&base_bytes, &base_count);
      a = sz_string_from_cstr("a");
      b = sz_string_from_cstr("b");
      {
        SzStream *left = sz_stream_emit(a);
        SzStream *right = sz_stream_emit(b);
        st = sz_stream_interleave(left, right);
        sz_release(left);
        sz_release(right);
      }
      sz_release(a);
      sz_release(b);
      r = sz_io_unsafe_run(sz_stream_compile_to_list(st));
      assert(r.ok);
      sz_release(r.value);
      sz_release(st);
      sz_alloc_stats(&live_bytes, &live_count);
      assert(live_count == base_count);
      assert(live_bytes == base_bytes);

      sz_alloc_stats(&base_bytes, &base_count);
      a = sz_string_from_cstr("a");
      b = sz_string_from_cstr("b");
      tail = sz_list_cons(b, NULL);
      sz_release(b);
      ys = sz_list_cons(a, tail);
      sz_release(a);
      sz_release(tail);
      {
        SzStream *inner = sz_stream_emits(ys);
        st = sz_stream_map(inner, stream_bang_sync, NULL);
        sz_release(inner);
      }
      sz_release(ys);
      r = sz_io_unsafe_run(sz_stream_compile_to_list(st));
      assert(r.ok);
      sz_release(r.value);
      sz_release(st);
      sz_alloc_stats(&live_bytes, &live_count);
      assert(live_count == base_count);
      assert(live_bytes == base_bytes);

      sz_alloc_stats(&base_bytes, &base_count);
      a = sz_string_from_cstr("a");
      empty = sz_string_from_cstr("");
      b = sz_string_from_cstr("b");
      tail = sz_list_cons(b, NULL);
      sz_release(b);
      mid = sz_list_cons(empty, tail);
      sz_release(empty);
      sz_release(tail);
      ys = sz_list_cons(a, mid);
      sz_release(a);
      sz_release(mid);
      {
        SzStream *inner = sz_stream_emits(ys);
        st = sz_stream_filter(inner, stream_nonempty, NULL);
        sz_release(inner);
      }
      sz_release(ys);
      r = sz_io_unsafe_run(sz_stream_compile_to_list(st));
      assert(r.ok);
      sz_release(r.value);
      sz_release(st);
      sz_alloc_stats(&live_bytes, &live_count);
      assert(live_count == base_count);
      assert(live_bytes == base_bytes);

      sz_alloc_stats(&base_bytes, &base_count);
      a = sz_string_from_cstr("a");
      b = sz_string_from_cstr("b");
      tail = sz_list_cons(b, NULL);
      sz_release(b);
      ys = sz_list_cons(a, tail);
      sz_release(a);
      sz_release(tail);
      {
        SzStream *inner = sz_stream_emits(ys);
        st = sz_stream_drop(inner, 1);
        sz_release(inner);
      }
      sz_release(ys);
      r = sz_io_unsafe_run(sz_stream_compile_to_list(st));
      assert(r.ok);
      sz_release(r.value);
      sz_release(st);
      sz_alloc_stats(&live_bytes, &live_count);
      assert(live_count == base_count);
      assert(live_bytes == base_bytes);

      sz_alloc_stats(&base_bytes, &base_count);
      a = sz_string_from_cstr("d");
      st = sz_stream_emit(a);
      sz_release(a);
      r = sz_io_unsafe_run(sz_stream_drain(st));
      assert(r.ok);
      sz_release(r.value);
      sz_release(st);
      sz_alloc_stats(&live_bytes, &live_count);
      assert(live_count == base_count);
      assert(live_bytes == base_bytes);

      sz_alloc_stats(&base_bytes, &base_count);
      a = sz_string_from_cstr("");
      b = sz_string_from_cstr("a");
      tail = sz_list_cons(b, NULL);
      sz_release(b);
      ys = sz_list_cons(a, tail);
      sz_release(a);
      sz_release(tail);
      st = sz_stream_emits(ys);
      sz_release(ys);
      r = sz_io_unsafe_run(sz_stream_exists(st, stream_nonempty, NULL));
      assert(r.ok);
      sz_release(r.value);
      sz_release(st);
      sz_alloc_stats(&live_bytes, &live_count);
      assert(live_count == base_count);
      assert(live_bytes == base_bytes);

      sz_alloc_stats(&base_bytes, &base_count);
      fail = sz_io_fail_cstr("boom");
      st = sz_stream_eval(fail);
      sz_release(fail);
      r = sz_io_unsafe_run(sz_stream_compile_to_list(st));
      assert(!r.ok);
      sz_error_free(r.error);
      sz_release(st);
      sz_alloc_stats(&live_bytes, &live_count);
      assert(live_count == base_count);
      assert(live_bytes == base_bytes);
    }
  }

  /* sleep */
  r = sz_io_unsafe_run(sz_io_sleep_ms(1));
  assert(r.ok);

  /* race prefers non-sleep winner */
  r = sz_io_unsafe_run(
      race_drop(sz_io_sleep_ms(20), pure_drop((void *)(intptr_t)99)));
  assert(r.ok);
  assert((intptr_t)r.value == 99);

  /* Live: losing sleep must not block the winner for the full duration. */
  {
    int64_t t0 = sz_clock_monotonic_ms_sync();
    int64_t t1;
    r = sz_io_unsafe_run(
        race_drop(sz_io_sleep_ms(300), sz_io_sleep_ms(1)));
    t1 = sz_clock_monotonic_ms_sync();
    assert(r.ok);
    assert(t1 - t0 < 80);
  }

  /* A parked finalizer keeps cancellation state until it completes. */
  {
    sz_testrt_install();
    r = sz_io_unsafe_run(timeout_drop(1, ensure_drop(sz_io_sleep_ms(300),
                                                   sz_io_sleep_ms(10))));
    assert(!r.ok);
    assert(r.error && !strcmp(sz_string_cstr(r.error->message), "timeout"));
    sz_error_free(r.error);
    sz_testrt_reset();
  }

  /* race and timeout resume after the loser's finalizer runs. */
  delay_calls = 0;
  r = sz_io_unsafe_run(fm_drop(
      race_drop(ensure_drop(sz_io_sleep_ms(300), slow_inc()), sz_io_sleep_ms(1)),
      cont_delay_calls, NULL));
  assert(r.ok);
  assert((intptr_t)r.value == 1);
  delay_calls = 0;
  r = sz_io_unsafe_run(handle_drop(
      timeout_drop(1, ensure_drop(sz_io_sleep_ms(300), slow_inc())),
      handle_delay_calls, NULL));
  assert(r.ok);
  assert((intptr_t)r.value == 1);

  /* A separate fork cannot complete a structured join. */
  {
    SzDeferred *gate = sz_deferred_make();
    SzPair *pair;
    sz_testrt_install();
    r = sz_io_unsafe_run(fm_drop(
        fork_drop(fm_drop(sz_deferred_get(gate), after_sleep_tag,
                          (void *)(intptr_t)30)),
        fork_then_both, gate));
    assert(r.ok);
    pair = r.value;
    assert(pair && (intptr_t)pair->left == 10 && (intptr_t)pair->right == 20);
    sz_pair_free(pair);
    sz_deferred_free(gate);
    sz_testrt_reset();
  }

  /* both */
  r = sz_io_unsafe_run(
      both_drop(pure_drop((void *)(intptr_t)1), pure_drop((void *)(intptr_t)2)));
  assert(r.ok);
  {
    SzPair *p = (SzPair *)r.value;
    assert(p && (intptr_t)p->left == 1 && (intptr_t)p->right == 2);
    sz_pair_free(p);
  }

  {
    SzString *a = sz_string_from_cstr("L");
    SzString *b = sz_string_from_cstr("R");
    SzPair *p = sz_pair_new(a, b);
    sz_release(a);
    sz_release(b);
    assert(p && strcmp(sz_string_cstr((SzString *)p->left), "L") == 0);
    assert(strcmp(sz_string_cstr((SzString *)p->right), "R") == 0);
    assert(sz_pair_left(p) == p->left);
    assert(sz_pair_right(p) == p->right);
    sz_pair_free(p);
  }

  /* Leftover pair payloads drop on free. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;

    sz_alloc_stats(&base_bytes, &base_count);
    r = sz_io_unsafe_run(both_drop(pure_drop(sz_string_from_cstr("L")),
                                    pure_drop(sz_string_from_cstr("R"))));
    assert(r.ok);
    sz_pair_free((SzPair *)r.value);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* string ops */
  {
    SzString *a = sz_string_from_cstr("foo");
    SzString *b = sz_string_from_cstr("bar");
    SzString *c = sz_string_concat(a, b);
    assert(strcmp(sz_string_cstr(c), "foobar") == 0);
    assert(sz_string_len(c) == 6);
    assert(sz_string_eq(c, sz_string_from_cstr("foobar")));
    assert(sz_string_char_at(c, 0) == 'f');
    SzString *sl = sz_string_slice(c, 3, 6);
    assert(strcmp(sz_string_cstr(sl), "bar") == 0);
    assert(sz_string_index_of(c, b) == 3);
    assert(sz_string_starts_with(c, a) == 1);
    assert(sz_string_starts_with(c, b) == 0);
    assert(sz_string_starts_with(c, sz_string_from_cstr("")) == 1);
    assert(sz_string_starts_with(c, sz_string_from_cstr("foobarbaz")) == 0);
    assert(sz_string_contains(c, b) == 1);
    assert(sz_string_contains(c, sz_string_from_cstr("zz")) == 0);
    assert(sz_string_contains(c, sz_string_from_cstr("")) == 1);
    assert(sz_string_matches(sz_string_from_cstr("abc123"),
                             sz_string_from_cstr("[a-z]+[0-9]+")) == 1);
    assert(sz_string_matches(sz_string_from_cstr("abc123x"),
                             sz_string_from_cstr("[a-z]+[0-9]+")) == 0);
    assert(sz_string_matches(sz_string_from_cstr("abc"),
                             sz_string_from_cstr("^[a-z]+$")) == 1);
    assert(sz_string_matches(sz_string_from_cstr("a"), sz_string_from_cstr("[")) ==
           0);
    assert(sz_string_matches(sz_string_from_cstr(""), sz_string_from_cstr("")) ==
           1);
    assert(sz_string_matches(sz_string_from_cstr("a"), sz_string_from_cstr("")) ==
           0);
    {
      SzList *cap = sz_string_capture(sz_string_from_cstr("abc123"),
                                      sz_string_from_cstr("([a-z]+)([0-9]+)"));
      assert(sz_list_len(cap) == 3);
      assert(strcmp(sz_string_cstr((SzString *)cap->head), "abc123") == 0);
      assert(strcmp(sz_string_cstr((SzString *)cap->tail->head), "abc") == 0);
      assert(strcmp(sz_string_cstr((SzString *)cap->tail->tail->head), "123") ==
             0);
      sz_release(cap);
      cap = sz_string_capture(sz_string_from_cstr("abc123x"),
                              sz_string_from_cstr("([a-z]+)([0-9]+)"));
      assert(sz_list_len(cap) == 3);
      sz_release(cap);
      cap = sz_string_capture(sz_string_from_cstr("abc123"),
                              sz_string_from_cstr("^[a-z]+$"));
      assert(cap == NULL);
      cap = sz_string_capture(sz_string_from_cstr("a"), sz_string_from_cstr("["));
      assert(cap == NULL);
      cap = sz_string_capture(sz_string_from_cstr("a"), sz_string_from_cstr(""));
      assert(cap == NULL);
    }
    {
      SzString *rep = sz_string_replace_match(sz_string_from_cstr("a1b"),
                                              sz_string_from_cstr("[0-9]"),
                                              sz_string_from_cstr("x"));
      assert(strcmp(sz_string_cstr(rep), "axb") == 0);
      sz_release(rep);
      rep = sz_string_replace_match(sz_string_from_cstr("ab"),
                                    sz_string_from_cstr("[0-9]"),
                                    sz_string_from_cstr("x"));
      assert(strcmp(sz_string_cstr(rep), "ab") == 0);
      sz_release(rep);
      rep = sz_string_replace_match(sz_string_from_cstr("a1b"),
                                    sz_string_from_cstr("["),
                                    sz_string_from_cstr("x"));
      assert(strcmp(sz_string_cstr(rep), "a1b") == 0);
      sz_release(rep);
    }
    assert(sz_string_ends_with(c, b) == 1);
    assert(sz_string_ends_with(c, a) == 0);
    assert(sz_string_ends_with(c, sz_string_from_cstr("")) == 1);
    assert(sz_string_to_int(sz_string_from_cstr("42"), 0) == 42);
    assert(sz_string_to_int(sz_string_from_cstr("-7"), 0) == -7);
    assert(sz_string_to_int(sz_string_from_cstr("x"), 9) == 9);
    assert(sz_string_to_int(sz_string_from_cstr("42x"), 9) == 9);
    assert(sz_string_to_int(sz_string_from_cstr(""), 9) == 9);

    {
      const char *valid[] = {"0", "-0", "+42", "0007", "9223372036854775807",
                             "-9223372036854775808"};
      const int64_t expected[] = {0, 0, 42, 7, INT64_MAX, INT64_MIN};
      const char *invalid[] = {"", "+", "-", " 1", "1 ", "1x", "1.0", "1e2",
                               "9223372036854775808", "-9223372036854775809"};
      for (size_t i = 0; i < sizeof valid / sizeof valid[0]; i++) {
        SzString *input = sz_string_from_cstr(valid[i]);
        SzAdt *result = sz_string_parse_int(input);
        sz_release(input);
        assert(sz_adt_tag(result) == 1);
        assert(sz_unbox_i64(sz_adt_payload(result)) == expected[i]);
        sz_release(result);
      }
      for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
        SzString *input = sz_string_from_cstr(invalid[i]);
        SzAdt *result = sz_string_parse_int(input);
        sz_release(input);
        assert(sz_adt_tag(result) == 0);
        sz_release(result);
      }
      SzString *input = sz_string_from_bytes("7\0x", 3);
      SzAdt *result = sz_string_parse_int(input);
      sz_release(input);
      assert(sz_adt_tag(result) == 0);
      sz_release(result);
      input = sz_string_from_cstr("{\"quantity\":null}");
      SzAdt *parsed = sz_json_parse(input);
      SzAdt *json = (SzAdt *)sz_adt_payload(parsed);
      SzString *key = sz_string_from_cstr("quantity");
      result = sz_json_field(json, key);
      sz_release(key);
      sz_release(parsed);
      sz_release(input);
      assert(sz_adt_tag(result) == 1);
      assert(sz_json_is_null((SzAdt *)sz_adt_payload(result)));
      key = sz_string_from_cstr("missing");
      SzAdt *missing = sz_json_field((SzAdt *)sz_adt_payload(result), key);
      assert(sz_adt_tag(missing) == 0);
      assert(strcmp(sz_string_cstr((SzString *)sz_adt_payload(missing)),
                    "Json.field: expected object") == 0);
      sz_release(result);
      sz_release(missing);
      input = sz_string_from_cstr("{}");
      parsed = sz_json_parse(input);
      missing = sz_json_field((SzAdt *)sz_adt_payload(parsed), key);
      sz_release(parsed);
      sz_release(input);
      sz_release(key);
      assert(sz_adt_tag(missing) == 0);
      assert(strcmp(sz_string_cstr((SzString *)sz_adt_payload(missing)),
                    "Json.field: missing field") == 0);
      sz_release(missing);
      json_path_expect("{\"order\":{}}", 0, "Json.path: missing field order.quantity", 0, 0);
      json_path_expect("{\"order\":1}", 0, "Json.path: wrong case at order.quantity", 0, 0);
      json_path_expect("[]", 0, "Json.path: wrong case at order", 0, 0);
      json_path_expect("{\"order\":null}", 0, "Json.path: wrong case at order.quantity", 0, 0);
      json_path_expect("{\"order\":{\"quantity\":null}}", 1, "", 1, 0);
      json_path_expect("{\"order\":{\"quantity\":7}}", 1, "", 0, 7);
    }
    {
      SzString *rep = sz_string_replace(c, a, b);
      assert(strcmp(sz_string_cstr(rep), "barbar") == 0);
      sz_string_free(rep);
      rep = sz_string_replace(sz_string_from_cstr("aaa"), sz_string_from_cstr("aa"),
                              sz_string_from_cstr("b"));
      assert(strcmp(sz_string_cstr(rep), "ba") == 0);
      sz_string_free(rep);
      rep = sz_string_replace(c, sz_string_from_cstr(""), b);
      assert(strcmp(sz_string_cstr(rep), "foobar") == 0);
      sz_string_free(rep);
    }
    {
      SzString *s = sz_string_from_cstr("a,,b");
      SzString *sep = sz_string_from_cstr(",");
      SzString *empty = sz_string_from_cstr("");
      SzList *xs = sz_string_split(s, sep);
      SzList *one;
      SzList *blank;
      assert(sz_list_len(xs) == 3);
      assert(strcmp(sz_string_cstr(xs->head), "a") == 0);
      assert(strcmp(sz_string_cstr(xs->tail->head), "") == 0);
      assert(strcmp(sz_string_cstr(xs->tail->tail->head), "b") == 0);
      sz_list_free(xs);
      one = sz_string_split(s, empty);
      assert(sz_list_len(one) == 1);
      assert(strcmp(sz_string_cstr(one->head), "a,,b") == 0);
      sz_list_free(one);
      blank = sz_string_split(empty, sep);
      assert(sz_list_len(blank) == 1);
      assert(strcmp(sz_string_cstr(blank->head), "") == 0);
      sz_list_free(blank);
      sz_string_free(s);
      sz_string_free(sep);
      sz_string_free(empty);
    }
    {
      SzList *xs = sz_string_lines(sz_string_from_cstr("a\n\nb"));
      SzList *trail = sz_string_lines(sz_string_from_cstr("a\n"));
      SzList *none = sz_string_lines(sz_string_from_cstr(""));
      SzList *one_blank = sz_string_lines(sz_string_from_cstr("\n"));
      SzList *crlf = sz_string_lines(sz_string_from_cstr("a\r\nb"));
      assert(sz_list_len(xs) == 3);
      assert(strcmp(sz_string_cstr(xs->head), "a") == 0);
      assert(strcmp(sz_string_cstr(xs->tail->head), "") == 0);
      assert(strcmp(sz_string_cstr(xs->tail->tail->head), "b") == 0);
      assert(sz_list_len(trail) == 1);
      assert(strcmp(sz_string_cstr(trail->head), "a") == 0);
      assert(sz_list_len(none) == 0);
      assert(sz_list_len(one_blank) == 1);
      assert(strcmp(sz_string_cstr(one_blank->head), "") == 0);
      assert(sz_list_len(crlf) == 2);
      assert(strcmp(sz_string_cstr(crlf->head), "a") == 0);
      assert(strcmp(sz_string_cstr(crlf->tail->head), "b") == 0);
      sz_list_free(xs);
      sz_list_free(trail);
      sz_list_free(none);
      sz_list_free(one_blank);
      sz_list_free(crlf);
    }
    {
      assert(sz_string_is_empty(sz_string_from_cstr("")) == 1);
      assert(sz_string_is_empty(sz_string_from_cstr("a")) == 0);
      assert(sz_string_is_empty(NULL) == 1);
      assert(sz_string_non_empty(sz_string_from_cstr("")) == 0);
      assert(sz_string_non_empty(sz_string_from_cstr("a")) == 1);
      assert(sz_string_non_empty(NULL) == 0);
      {
        SzString *low = sz_string_to_lower(sz_string_from_cstr("AbC!"));
        SzString *up = sz_string_to_upper(sz_string_from_cstr("AbC!"));
        SzString *rep = sz_string_repeat(sz_string_from_cstr("ab"), 3);
        SzString *none = sz_string_repeat(sz_string_from_cstr("ab"), 0);
        assert(strcmp(sz_string_cstr(low), "abc!") == 0);
        assert(strcmp(sz_string_cstr(up), "ABC!") == 0);
        {
          SzString *cap = sz_string_capitalize(sz_string_from_cstr("hello"));
          SzString *keep = sz_string_capitalize(sz_string_from_cstr("Hello"));
          SzString *empty = sz_string_capitalize(sz_string_from_cstr(""));
          SzString *digit = sz_string_capitalize(sz_string_from_cstr("1ab"));
          assert(strcmp(sz_string_cstr(cap), "Hello") == 0);
          assert(strcmp(sz_string_cstr(keep), "Hello") == 0);
          assert(sz_string_is_empty(empty) == 1);
          assert(strcmp(sz_string_cstr(digit), "1ab") == 0);
          sz_string_free(cap);
          sz_string_free(keep);
          sz_string_free(empty);
          sz_string_free(digit);
        }
        assert(strcmp(sz_string_cstr(rep), "ababab") == 0);
        assert(sz_string_is_empty(none) == 1);
        sz_string_free(low);
        sz_string_free(up);
        sz_string_free(rep);
        sz_string_free(none);
      }
    }
    {
      SzString *pre = sz_string_strip_prefix(sz_string_from_cstr("abc"), sz_string_from_cstr("a"));
      SzString *keep = sz_string_strip_prefix(sz_string_from_cstr("abc"), sz_string_from_cstr("z"));
      SzString *suf = sz_string_strip_suffix(sz_string_from_cstr("abc"), sz_string_from_cstr("c"));
      SzString *left = sz_string_pad_left(sz_string_from_cstr("a"), 3, sz_string_from_cstr("x"));
      SzString *right = sz_string_pad_right(sz_string_from_cstr("a"), 3, sz_string_from_cstr("x"));
      SzString *shortp = sz_string_pad_left(sz_string_from_cstr("abcd"), 2, sz_string_from_cstr("x"));
      SzString *nopad = sz_string_pad_left(sz_string_from_cstr("a"), 3, sz_string_from_cstr(""));
      assert(strcmp(sz_string_cstr(pre), "bc") == 0);
      assert(strcmp(sz_string_cstr(keep), "abc") == 0);
      assert(strcmp(sz_string_cstr(suf), "ab") == 0);
      assert(strcmp(sz_string_cstr(left), "xxa") == 0);
      assert(strcmp(sz_string_cstr(right), "axx") == 0);
      assert(strcmp(sz_string_cstr(shortp), "abcd") == 0);
      assert(strcmp(sz_string_cstr(nopad), "a") == 0);
      {
        SzString *e = sz_string_from_cstr("\xc3\xa9");
        SzString *px = sz_string_from_cstr("x");
        SzString *p3 = sz_string_pad_left(e, 3, px);
        SzString *a = sz_string_from_cstr("a");
        SzString *mb = sz_string_pad_left(a, 4, e);
        assert(strcmp(sz_string_cstr(p3), "xx\xc3\xa9") == 0);
        assert(sz_string_ulen(p3) == 3);
        assert(sz_string_ulen(mb) == 4);
        assert(sz_string_len(mb) == 7);
        sz_string_free(e);
        sz_string_free(px);
        sz_string_free(p3);
        sz_string_free(a);
        sz_string_free(mb);
      }
      assert(sz_string_is_blank(sz_string_from_cstr(" \t\n")) == 1);
      assert(sz_string_is_blank(sz_string_from_cstr(" a")) == 0);
      assert(sz_string_is_blank(NULL) == 1);
      {
        SzString *hay = sz_string_from_cstr("ababa");
        SzString *ba = sz_string_from_cstr("ba");
        SzString *t = sz_string_take(hay, 2);
        SzString *d = sz_string_drop(hay, 1);
        SzString *t0 = sz_string_take(hay, 0);
        SzString *d0 = sz_string_drop(hay, 0);
        SzString *over = sz_string_take(hay, 9);
        SzString *gone = sz_string_drop(hay, 9);
        SzString *tr = sz_string_take_right(hay, 2);
        SzString *dr = sz_string_drop_right(hay, 1);
        assert(sz_string_last_index_of(hay, ba) == 3);
        assert(sz_string_last_index_of(hay, sz_string_from_cstr("z")) == -1);
        assert(sz_string_last_index_of(hay, sz_string_from_cstr("")) == 5);
        assert(sz_string_uchar_at(hay, 0) == 'a');
        assert(sz_string_uchar_at(hay, 4) == 'a');
        assert(sz_string_uchar_at(hay, 5) == -1);
        assert(sz_string_uchar_at(hay, -1) == -1);
        assert(strcmp(sz_string_cstr(t), "ab") == 0);
        assert(strcmp(sz_string_cstr(d), "baba") == 0);
        assert(strcmp(sz_string_cstr(t0), "") == 0);
        assert(strcmp(sz_string_cstr(d0), "ababa") == 0);
        assert(strcmp(sz_string_cstr(over), "ababa") == 0);
        assert(strcmp(sz_string_cstr(gone), "") == 0);
        assert(strcmp(sz_string_cstr(tr), "ba") == 0);
        assert(strcmp(sz_string_cstr(dr), "abab") == 0);
        {
          SzString *rev = sz_string_reverse(sz_string_from_cstr("abc"));
          SzString *empty = sz_string_reverse(sz_string_from_cstr(""));
          assert(strcmp(sz_string_cstr(rev), "cba") == 0);
          assert(strcmp(sz_string_cstr(empty), "") == 0);
          sz_string_free(rev);
          sz_string_free(empty);
        }
        {
          /* Concatenation preserves bytes and code points at every split. */
          {
            const char bytes[] = {'a', 0, 'z', (char)0xc3, (char)0xa9,
                                  (char)0xf0, (char)0x9f, (char)0x98,
                                  (char)0x80, (char)0x80, (char)0xff};
            size_t end, split;
            for (end = 0; end <= sizeof(bytes); end++) {
              SzString *whole = sz_string_from_bytes(bytes, end);
              for (split = 0; split <= end; split++) {
                SzString *left = sz_string_from_bytes(bytes, split);
                SzString *right = sz_string_from_bytes(bytes + split, end - split);
                SzString *joined = sz_string_concat(left, right);
                int64_t cp;
                assert(joined->len == whole->len);
                assert(!memcmp(joined->data, whole->data, end + 1));
                assert(joined->is_ascii == whole->is_ascii);
                assert(sz_string_ulen(joined) == sz_string_ulen(whole));
                for (cp = -1; cp <= sz_string_ulen(whole); cp++)
                  assert(sz_string_uchar_at(joined, cp) == sz_string_uchar_at(whole, cp));
                sz_release(joined);
                sz_release(right);
                sz_release(left);
              }
              sz_release(whole);
            }
          }
          /* UTF-8 code-point ops: "a\xc3\xa9z" is a, e-acute, z. */
          const char *acute = "a\xc3\xa9z";
          SzString *u = sz_string_from_cstr(acute);
          SzString *sl = sz_string_uslice(u, 1, 2);
          SzString *tk = sz_string_utake(u, 2);
          SzString *dr = sz_string_udrop(u, 2);
          SzString *tr = sz_string_utake_right(u, 2);
          SzString *drr = sz_string_udrop_right(u, 2);
          SzString *rv = sz_string_ureverse(u);
          SzString *ndl = sz_string_from_cstr("z");
          assert(sz_string_len(u) == 4);      /* bytes stay bytes */
          assert(sz_string_ulen(u) == 3);
          assert(sz_string_uchar_at(u, 0) == 'a');
          assert(sz_string_uchar_at(u, 1) == 0xE9);
          assert(sz_string_uchar_at(u, 2) == 'z');
          assert(sz_string_uchar_at(u, 3) == -1);
          assert(sz_string_len(sl) == 2 && memcmp(sz_string_cstr(sl), "\xc3\xa9", 2) == 0);
          assert(sz_string_ulen(tk) == 2 && sz_string_uchar_at(tk, 1) == 0xE9);
          assert(strcmp(sz_string_cstr(dr), "z") == 0);
          assert(sz_string_ulen(tr) == 2 && sz_string_uchar_at(tr, 0) == 0xE9);
          assert(strcmp(sz_string_cstr(drr), "a") == 0);
          assert(sz_string_ulen(rv) == 3 && sz_string_uchar_at(rv, 0) == 'z' && sz_string_uchar_at(rv, 1) == 0xE9);
          {
            SzString *eonly = sz_string_uslice(u, 1, 2);
            SzString *mid = sz_string_slice(eonly, 1, 2);
            assert(sz_string_len(mid) == 1);
            assert(sz_string_is_empty(mid) == 0);
            assert(sz_string_ulen(mid) == 1);
            assert(sz_string_uchar_at(mid, 0) == 0xA9);
            assert(sz_string_uchar_at(mid, 1) == -1);
            sz_string_free(mid);
            sz_string_free(eonly);
          }
          {
            SzString *eonly = sz_string_uslice(u, 1, 2);
            SzString *px = sz_string_from_cstr("x");
            SzString *p3 = sz_string_pad_left(eonly, 3, px);
            SzString *aone = sz_string_uslice(u, 0, 1);
            SzString *mb = sz_string_pad_left(aone, 4, eonly);
            assert(sz_string_ulen(p3) == 3);
            assert(sz_string_uchar_at(p3, 0) == 'x');
            assert(sz_string_uchar_at(p3, 1) == 'x');
            assert(sz_string_uchar_at(p3, 2) == 0xE9);
            assert(sz_string_ulen(mb) == 4);
            assert(sz_string_len(mb) == 7);
            assert(sz_string_uchar_at(mb, 0) == 0xE9);
            assert(sz_string_uchar_at(mb, 3) == 'a');
            sz_string_free(eonly);
            sz_string_free(px);
            sz_string_free(p3);
            sz_string_free(aone);
            sz_string_free(mb);
          }
          {
            /* Sequential walk, then a lower index. Leading non-ASCII must stay O(n). */
            SzString *fwd = sz_string_from_cstr("\xc3\xa9" "abcdefghijklmnopqrstuvwxyz");
            int64_t i;
            assert(sz_string_ulen(fwd) == 27);
            assert(sz_string_uchar_at(fwd, 0) == 0xE9);
            for (i = 1; i < 27; i++)
              assert(sz_string_uchar_at(fwd, i) == (int64_t)('a' + (int)(i - 1)));
            assert(sz_string_uchar_at(fwd, 0) == 0xE9);
            assert(sz_string_uchar_at(fwd, 26) == 'z');
            sz_string_free(fwd);
          }
          {
            /* Scan to the end, then slice behind the cursor. Match a fresh string. */
            const char bytes[] = {
                'a', (char)0xc3, (char)0xa9, (char)0xe4, (char)0xb8, (char)0xad,
                (char)0xf0, (char)0x9f, (char)0x98, (char)0x80, (char)0x80,
                (char)0xff, (char)0xc3, 'Z'};
            SzString *scanned = sz_string_from_bytes(bytes, sizeof(bytes));
            SzString *fresh = sz_string_from_bytes(bytes, sizeof(bytes));
            int64_t n = sz_string_ulen(scanned);
            int64_t cp;
            int64_t start;
            int64_t end;
            for (cp = 0; cp < n; cp++)
              assert(sz_string_uchar_at(scanned, cp) == sz_string_uchar_at(fresh, cp));
            assert(sz_string_uchar_at(scanned, n) == -1);
            for (start = 0; start <= n; start++) {
              for (end = start; end <= n; end++) {
                SzString *clean = sz_string_from_bytes(bytes, sizeof(bytes));
                SzString *got = sz_string_uslice(scanned, start, end);
                SzString *exp = sz_string_uslice(clean, start, end);
                assert(sz_string_len(got) == sz_string_len(exp));
                assert(memcmp(sz_string_cstr(got), sz_string_cstr(exp),
                              (size_t)sz_string_len(exp) + 1) == 0);
                sz_string_free(got);
                sz_string_free(exp);
                sz_string_free(clean);
              }
            }
            sz_string_free(scanned);
            sz_string_free(fresh);
          }
          assert(sz_string_uindex_of(u, ndl) == 2);
          assert(sz_string_ulast_index_of(u, ndl) == 2);
          assert(sz_string_uindex_of(u, u) == 0);
          sz_string_free(u);
          sz_string_free(sl);
          sz_string_free(tk);
          sz_string_free(dr);
          sz_string_free(tr);
          sz_string_free(drr);
          sz_string_free(rv);
          sz_string_free(ndl);
        }
        {
          /* ASCII strings take the byte fast path with identical results. */
          SzString *a = sz_string_from_cstr("ab");
          assert(a->is_ascii == 1);
          assert(sz_string_ulen(a) == 2);
          assert(sz_string_uchar_at(a, 1) == 'b');
          assert(strcmp(sz_string_cstr(sz_string_uslice(a, 0, 1)), "a") == 0);
          sz_string_free(a);
        }
        sz_string_free(t);
        sz_string_free(d);
        sz_string_free(t0);
        sz_string_free(d0);
        sz_string_free(over);
        sz_string_free(gone);
        sz_string_free(tr);
        sz_string_free(dr);
        sz_string_free(hay);
        sz_string_free(ba);
      }
      sz_string_free(pre);
      sz_string_free(keep);
      sz_string_free(suf);
      sz_string_free(left);
      sz_string_free(right);
      sz_string_free(shortp);
      sz_string_free(nopad);
    }
    {
      SzString *tr = sz_string_trim(sz_string_from_cstr("  foo\t"));
      assert(strcmp(sz_string_cstr(tr), "foo") == 0);
      tr = sz_string_trim(sz_string_from_cstr("bar"));
      assert(strcmp(sz_string_cstr(tr), "bar") == 0);
      tr = sz_string_trim(sz_string_from_cstr(" \t\n"));
      assert(sz_string_len(tr) == 0);
    }
    assert(strcmp(sz_string_cstr(sz_string_from_int(42)), "42") == 0);
    assert(strcmp(sz_string_cstr(sz_string_from_bool(1)), "true") == 0);
    assert(strcmp(sz_string_cstr(sz_string_from_bool(0)), "false") == 0);
    assert(strcmp(sz_string_cstr(sz_string_from_float(1.5)), "1.5") == 0);
    assert(strcmp(sz_string_cstr(sz_string_from_float(2.0)), "2.0") == 0);
    assert(strcmp(sz_string_cstr(sz_string_from_float(-1.5)), "-1.5") == 0);
  }

  /* Builder: unique grow-in-place, copy-on-write when shared */
  {
    SzBuilder *b = sz_builder_new();
    SzBuilder *n;
    SzString *x = sz_string_from_cstr("x");
    SzString *a = sz_string_from_cstr("a");
    SzString *out;
    SzBuilder *shared;
    SzBuilder *c;
    int i;
    assert(strcmp(sz_alloc_kind_name(SZ_RC_BUILDER), "builder") == 0);
    out = sz_builder_result(b);
    assert(sz_string_len(out) == 0);
    sz_string_free(out);
    n = sz_builder_append(b, a);
    sz_builder_free(b);
    b = n;
    out = sz_builder_result(b);
    assert(strcmp(sz_string_cstr(out), "a") == 0);
    sz_string_free(out);
    sz_retain(b);
    shared = b;
    c = sz_builder_append(shared, x);
    out = sz_builder_result(shared);
    assert(strcmp(sz_string_cstr(out), "a") == 0);
    sz_string_free(out);
    out = sz_builder_result(c);
    assert(strcmp(sz_string_cstr(out), "ax") == 0);
    sz_string_free(out);
    sz_builder_free(c);
    sz_builder_free(shared);
    sz_builder_free(b);
    b = sz_builder_new();
    for (i = 0; i < 2097152; i++) {
      n = sz_builder_append(b, x);
      sz_builder_free(b);
      b = n;
    }
    out = sz_builder_result(b);
    assert(sz_string_len(out) == 2097152);
    assert(sz_string_cstr(out)[0] == 'x');
    assert(sz_string_cstr(out)[2097151] == 'x');
    sz_string_free(out);
    sz_builder_free(b);
    sz_string_free(x);
    sz_string_free(a);
  }

  /* Closed-form sum vs 0+1+...+n */
  {
    assert(sz_oracle_sum_to(-3) == 0);
    assert(sz_oracle_sum_to(0) == 0);
    assert(sz_oracle_sum_to(1) == 1);
    assert(sz_oracle_sum_to(10) == 55);
  }

  /* list */
  {
    SzList *xs = sz_list_cons(sz_string_from_cstr("a"),
                              sz_list_cons(sz_string_from_cstr("b"), sz_list_nil()));
    assert(sz_list_len(xs) == 2);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(xs)), "a") == 0);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_at(xs, 1)), "b") == 0);
    SzString *j = test_list_join(xs, ",");
    assert(strcmp(sz_string_cstr(j), "a,b") == 0);
  }

  /* box */
  assert(sz_unbox_i64(sz_box_i64(7)) == 7);

  /* Structural ptr eq: lists, maps, ADTs, pairs, Either, errors. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *a;
    SzString *a2;
    SzString *b;
    SzString *c;
    SzString *v1;
    SzString *v2;
    SzList *xs;
    SzList *xs_tail;
    SzList *ys;
    SzList *ys_tail;
    SzList *zs;
    SzList *zs_tail;
    SzList *inner1;
    SzList *inner2;
    SzList *nest1;
    SzList *nest2;
    SzMap *m0;
    SzMap *m0b;
    SzMap *m1;
    SzMap *m2;
    SzMap *m3;
    SzAdt *red1;
    SzAdt *red2;
    SzAdt *blue;
    SzAdt *some1;
    SzAdt *some2;
    SzAdt *none;
    void *box1;
    void *box2;
    SzPair *p1;
    SzPair *p2;
    SzPair *p3;
    SzEither *er1;
    SzEither *er2;
    SzEither *el1;
    SzError *err1;
    SzError *err2;
    SzError *err3;
    sz_alloc_stats(&base_bytes, &base_count);
    a = sz_string_from_cstr("a");
    a2 = sz_string_from_cstr("a");
    b = sz_string_from_cstr("b");
    c = sz_string_from_cstr("c");
    xs_tail = sz_list_cons(b, NULL);
    xs = sz_list_cons(a, xs_tail);
    ys_tail = sz_list_cons(b, NULL);
    ys = sz_list_cons(a2, ys_tail);
    zs_tail = sz_list_cons(c, NULL);
    zs = sz_list_cons(a, zs_tail);
    assert(sz_ptr_eq(xs, ys) == 1);
    assert(sz_ptr_eq(xs, zs) == 0);
    assert(sz_ptr_eq(xs, NULL) == 0);
    inner1 = sz_list_cons(a, NULL);
    inner2 = sz_list_cons(a2, NULL);
    nest1 = sz_list_cons(inner1, NULL);
    nest2 = sz_list_cons(inner2, NULL);
    assert(sz_ptr_eq(nest1, nest2) == 1);
    v1 = sz_string_from_cstr("1");
    v2 = sz_string_from_cstr("2");
    m0 = sz_map_set(NULL, a, v1, 1);
    m1 = sz_map_set(m0, b, v2, 1);
    m0b = sz_map_set(NULL, b, v2, 1);
    m2 = sz_map_set(m0b, a, v1, 1);
    m3 = sz_map_set(NULL, a, v2, 1);
    assert(sz_ptr_eq(m1, m2) == 1);
    assert(sz_ptr_eq(m1, m3) == 0);
    red1 = sz_adt_new(0, NULL);
    red2 = sz_adt_new(0, NULL);
    blue = sz_adt_new(1, NULL);
    assert(sz_ptr_eq(red1, red2) == 1);
    assert(sz_ptr_eq(red1, blue) == 0);
    box1 = sz_box_i64(1);
    box2 = sz_box_i64(1);
    some1 = sz_adt_new(0, box1);
    some2 = sz_adt_new(0, box2);
    none = sz_adt_new(1, NULL);
    assert(sz_ptr_eq(some1, some2) == 1);
    assert(sz_ptr_eq(some1, none) == 0);
    p1 = sz_pair_new(a, b);
    p2 = sz_pair_new(a2, b);
    p3 = sz_pair_new(a, c);
    assert(sz_ptr_eq(p1, p2) == 1);
    assert(sz_ptr_eq(p1, p3) == 0);
    er1 = sz_either_right(a);
    er2 = sz_either_right(a2);
    err1 = sz_error_new(1, "boom");
    el1 = sz_either_left(err1);
    assert(sz_ptr_eq(er1, er2) == 1);
    assert(sz_ptr_eq(er1, el1) == 0);
    err2 = sz_error_new(1, "boom");
    err3 = sz_error_new(2, "boom");
    assert(sz_ptr_eq(err1, err2) == 1);
    assert(sz_ptr_eq(err1, err3) == 0);
    sz_release(err3);
    sz_release(err2);
    sz_either_free(el1);
    sz_release(err1);
    sz_either_free(er2);
    sz_either_free(er1);
    sz_pair_free(p3);
    sz_pair_free(p2);
    sz_pair_free(p1);
    sz_release(none);
    sz_release(some2);
    sz_release(some1);
    sz_release(box2);
    sz_release(box1);
    sz_release(blue);
    sz_release(red2);
    sz_release(red1);
    sz_release(m3);
    sz_release(m2);
    sz_release(m0b);
    sz_release(m1);
    sz_release(m0);
    sz_string_free(v2);
    sz_string_free(v1);
    sz_list_free(nest2);
    sz_list_free(nest1);
    sz_list_free(inner2);
    sz_list_free(inner1);
    sz_list_free(zs);
    sz_list_free(zs_tail);
    sz_list_free(ys);
    sz_list_free(ys_tail);
    sz_list_free(xs);
    sz_list_free(xs_tail);
    sz_string_free(c);
    sz_string_free(b);
    sz_string_free(a2);
    sz_string_free(a);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Fs roundtrip (live) */
  {
    const char *path = "build/test_fs_roundtrip.txt";
    r = sz_io_unsafe_run(sz_fs_mkdirs(sz_string_from_cstr("build")));
    assert(r.ok);
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr(path), sz_string_from_cstr("fs-note")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr(path)));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "fs-note") == 0);
    r = sz_io_unsafe_run(sz_fs_list(sz_string_from_cstr("build")));
    assert(r.ok);
    assert(!sz_list_is_empty((SzList *)r.value));
    {
      SzList *xs = (SzList *)r.value;
      int saw_file = 0;
      while (xs && !sz_list_is_empty(xs)) {
        SzPair *ent = (SzPair *)sz_list_head(xs);
        SzString *name = (SzString *)sz_pair_left(ent);
        int64_t is_dir = sz_unbox_i64(sz_pair_right(ent));
        if (strcmp(sz_string_cstr(name), "test_fs_roundtrip.txt") == 0) {
          saw_file = 1;
          assert(is_dir == 0);
        }
        xs = sz_list_tail(xs);
      }
      assert(saw_file);
    }
    r = sz_io_unsafe_run(sz_fs_exists(sz_string_from_cstr(path)));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 1);
    r = sz_io_unsafe_run(sz_fs_exists(sz_string_from_cstr("build/missing-fs-b1")));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);
    {
      SzString *j = sz_fs_join(sz_string_from_cstr("a"), sz_string_from_cstr("b"));
      SzString *d = sz_fs_dirname(sz_string_from_cstr("a/b/c"));
      SzString *b = sz_fs_basename(sz_string_from_cstr("a/b/c"));
      assert(strcmp(sz_string_cstr(j), "a/b") == 0);
      assert(strcmp(sz_string_cstr(d), "a/b") == 0);
      assert(strcmp(sz_string_cstr(b), "c") == 0);
      sz_release(j);
      sz_release(d);
      sz_release(b);
    }
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("build/b2_src.txt"), sz_string_from_cstr("src")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_rename(sz_string_from_cstr("build/b2_src.txt"),
                                     sz_string_from_cstr("build/b2_dst.txt")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_exists(sz_string_from_cstr("build/b2_src.txt")));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);
    r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr("build/b2_dst.txt")));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "src") == 0);
    r = sz_io_unsafe_run(sz_fs_delete(sz_string_from_cstr("build/b2_dst.txt")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_exists(sz_string_from_cstr("build/b2_dst.txt")));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);
    r = sz_io_unsafe_run(sz_fs_mkdirs(sz_string_from_cstr("build/b2_walk/a")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_write(sz_string_from_cstr("build/b2_walk/a/x.txt"),
                                    sz_string_from_cstr("w")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_walk(sz_string_from_cstr("build/b2_walk")));
    assert(r.ok);
    {
      SzList *xs = (SzList *)r.value;
      int saw_dir = 0;
      int saw_file = 0;
      while (xs && !sz_list_is_empty(xs)) {
        SzPair *ent = (SzPair *)sz_list_head(xs);
        SzString *name = (SzString *)sz_pair_left(ent);
        int64_t is_dir = sz_unbox_i64(sz_pair_right(ent));
        if (strcmp(sz_string_cstr(name), "a") == 0) {
          saw_dir = 1;
          assert(is_dir == 1);
        }
        if (strcmp(sz_string_cstr(name), "a/x.txt") == 0) {
          saw_file = 1;
          assert(is_dir == 0);
        }
        xs = sz_list_tail(xs);
      }
      assert(saw_dir);
      assert(saw_file);
    }
    r = sz_io_unsafe_run(sz_fs_rename(sz_string_from_cstr("build/b2_walk/a/x.txt"),
                                     sz_string_from_cstr("build/b2_walk/a/y.txt")));
    assert(r.ok);
    r = sz_io_unsafe_run(
        sz_fs_rename(sz_string_from_cstr("build/b2_walk/a/y.txt"),
                     sz_string_from_cstr("build/b2_missing/z.txt")));
    assert(!r.ok);
    sz_error_free(r.error);
    r = sz_io_unsafe_run(sz_fs_write(sz_string_from_cstr("build/b2_walk/a/clash.txt"),
                                    sz_string_from_cstr("c")));
    assert(r.ok);
    r = sz_io_unsafe_run(
        sz_fs_rename(sz_string_from_cstr("build/b2_walk/a/y.txt"),
                     sz_string_from_cstr("build/b2_walk/a/clash.txt")));
    assert(!r.ok);
    sz_error_free(r.error);
    r = sz_io_unsafe_run(sz_fs_delete(sz_string_from_cstr("build/b2_walk")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_exists(sz_string_from_cstr("build/b2_walk")));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);
    r = sz_io_unsafe_run(sz_fs_canonicalize(sz_string_from_cstr("build")));
    assert(r.ok);
    assert(sz_string_len((SzString *)r.value) > 0);

    r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr("build")));
    assert(!r.ok);
    sz_error_free(r.error);

    r = sz_io_unsafe_run(sz_fs_write(
        sz_string_from_cstr("build/test_fs_mkdirs_file"), sz_string_from_cstr("x")));
    assert(r.ok);
    r = sz_io_unsafe_run(
        sz_fs_mkdirs(sz_string_from_cstr("build/test_fs_mkdirs_file")));
    assert(!r.ok);
    sz_error_free(r.error);
    remove("build/test_fs_mkdirs_file");
    remove(path);
    r = sz_io_unsafe_run(sz_fs_mkdirs(sz_string_from_cstr("")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_mkdirs(sz_string_from_cstr(".")));
    assert(r.ok);
  }

  /* Live root-delete guard: throwaway dir only. Never delete / or the repo. */
  {
    char tmpl[] = "/tmp/scuzz-fs-XXXXXX";
    char oldcwd[2048];
    char *tmp;
    assert(getcwd(oldcwd, sizeof oldcwd) != NULL);
    tmp = mkdtemp(tmpl);
    assert(tmp != NULL);
    assert(chdir(tmp) == 0);
    r = sz_io_unsafe_run(sz_fs_mkdirs(sz_string_from_cstr("work")));
    assert(r.ok);
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("canary.txt"), sz_string_from_cstr("x")));
    assert(r.ok);
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("work/canary.txt"), sz_string_from_cstr("y")));
    assert(r.ok);
    assert(chdir("work") == 0);
    expect_fs_refused_root("./");
    assert(access("canary.txt", F_OK) == 0);
    expect_fs_refused_root("/.");
    expect_fs_refused_root("..");
    assert(access("canary.txt", F_OK) == 0);
    assert(access("../canary.txt", F_OK) == 0);
    r = sz_io_unsafe_run(sz_fs_delete(sz_string_from_cstr("../canary.txt")));
    assert(r.ok);
    assert(access("../canary.txt", F_OK) != 0);
    assert(chdir(oldcwd) == 0);
    r = sz_io_unsafe_run(sz_fs_delete(sz_string_from_cstr(tmp)));
    assert(r.ok);
  }

  /* TestRuntime: Fs graph built before install still uses mem-FS. */
  {
    SzIo *mk = sz_fs_mkdirs(sz_string_from_cstr("step"));
    SzIo *w = sz_fs_write(sz_string_from_cstr("step/x.txt"),
                          sz_string_from_cstr("step-mem"));
    SzIo *rd = sz_fs_read(sz_string_from_cstr("step/x.txt"));
    SzIo *ls = sz_fs_list(sz_string_from_cstr("step"));
    sz_testrt_install();
    r = sz_io_unsafe_run(mk);
    assert(r.ok);
    r = sz_io_unsafe_run(w);
    assert(r.ok);
    r = sz_io_unsafe_run(rd);
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "step-mem") == 0);
    r = sz_io_unsafe_run(ls);
    assert(r.ok);
    assert(!sz_list_is_empty((SzList *)r.value));
    {
      SzList *xs = (SzList *)r.value;
      SzPair *ent = (SzPair *)sz_list_head(xs);
      SzString *name = (SzString *)sz_pair_left(ent);
      int64_t is_dir = sz_unbox_i64(sz_pair_right(ent));
      assert(strcmp(sz_string_cstr(name), "x.txt") == 0);
      assert(is_dir == 0);
    }
    r = sz_io_unsafe_run(sz_fs_exists(sz_string_from_cstr("step/x.txt")));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 1);
    r = sz_io_unsafe_run(sz_fs_exists(sz_string_from_cstr("missing-mem")));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);
    r = sz_io_unsafe_run(sz_fs_rename(sz_string_from_cstr("step/x.txt"),
                                    sz_string_from_cstr("step/y.txt")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr("step/y.txt")));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "step-mem") == 0);
    r = sz_io_unsafe_run(sz_fs_walk(sz_string_from_cstr("step")));
    assert(r.ok);
    {
      SzList *xs = (SzList *)r.value;
      SzPair *ent = (SzPair *)sz_list_head(xs);
      SzString *name = (SzString *)sz_pair_left(ent);
      int64_t is_dir = sz_unbox_i64(sz_pair_right(ent));
      assert(strcmp(sz_string_cstr(name), "y.txt") == 0);
      assert(is_dir == 0);
    }
    r = sz_io_unsafe_run(sz_fs_delete(sz_string_from_cstr("step")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_exists(sz_string_from_cstr("step")));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);
    assert(access("step/x.txt", F_OK) != 0);
    sz_testrt_reset();
  }

  /* Clock.iso8601: UTC from epoch ms. Independent of the fake clock. */
  {
    SzString *s;
    s = sz_clock_iso8601(0);
    assert(strcmp(sz_string_cstr(s), "1970-01-01T00:00:00.000Z") == 0);
    sz_release(s);
    s = sz_clock_iso8601(1);
    assert(strcmp(sz_string_cstr(s), "1970-01-01T00:00:00.001Z") == 0);
    sz_release(s);
    s = sz_clock_iso8601(1000);
    assert(strcmp(sz_string_cstr(s), "1970-01-01T00:00:01.000Z") == 0);
    sz_release(s);
    s = sz_clock_iso8601(86400000);
    assert(strcmp(sz_string_cstr(s), "1970-01-02T00:00:00.000Z") == 0);
    sz_release(s);
    s = sz_clock_iso8601(-1);
    assert(strcmp(sz_string_cstr(s), "1969-12-31T23:59:59.999Z") == 0);
    sz_release(s);
    s = sz_clock_iso8601(946684800000);
    assert(strcmp(sz_string_cstr(s), "2000-01-01T00:00:00.000Z") == 0);
    sz_release(s);
    s = sz_clock_iso8601(1582934400000);
    assert(strcmp(sz_string_cstr(s), "2020-02-29T00:00:00.000Z") == 0);
    sz_release(s);
    s = sz_clock_iso8601(1582979445123);
    assert(strcmp(sz_string_cstr(s), "2020-02-29T12:30:45.123Z") == 0);
    sz_release(s);
    expect_round(0);
    expect_round(1);
    expect_round(-1);
    expect_round(1582934400000);
    expect_round(1582979445123);
    expect_round(-62167219200000);
    expect_parse("1970-01-01T00:00:00.1Z", 1, 100);
    expect_parse("1970-01-01T00:00:00.12Z", 1, 120);
    expect_parse("1970-01-01T00:00:01Z", 1, 1000);
    expect_parse("1970-01-01T00:00:00.000+00:00", 1, 0);
    expect_parse("1970-01-01T00:00:00.000+05:30", 1, -19800000);
    expect_parse("1970-01-01T05:30:00.000+05:30", 1, 0);
    expect_parse("2020-02-29T18:00:45.123+05:30", 1, 1582979445123);
    expect_parse("2020-02-28T16:00:00.000-08:00", 1, 1582934400000);
    expect_parse("2000-02-29T00:00:00.000Z", 1, 951782400000);
    expect_parse("1900-02-29T00:00:00.000Z", 0, 0);
    expect_parse("2020-02-29T23:59:60.000Z", 0, 0);
    expect_parse("2020-02-30T00:00:00.000Z", 0, 0);
    expect_parse("1970-01-01T00:00:00.000+18:00", 1, -64800000);
    expect_parse("1970-01-01T00:00:00.000+18:01", 0, 0);
    expect_parse("1970-01-01T00:00:00.000z", 0, 0);
    expect_parse("nope", 0, 0);
    expect_parse("", 0, 0);
    expect_parse("-1-01-01T00:00:00.000Z", 1, -62198755200000);
    expect_parse("10000-01-01T00:00:00.000Z", 1, 253402300800000);
    expect_parse("0000-01-01T00:00:00.000Z", 1, -62167219200000);
    expect_parse("970-01-01T00:00:00.000Z", 0, 0);
    s = sz_clock_zone(0, 330);
    assert(strcmp(sz_string_cstr(s), "1970-01-01T05:30:00.000+05:30") == 0);
    sz_release(s);
    s = sz_clock_zone(0, 0);
    assert(strcmp(sz_string_cstr(s), "1970-01-01T00:00:00.000Z") == 0);
    sz_release(s);
    s = sz_clock_zone(1582934400000, -480);
    assert(strcmp(sz_string_cstr(s), "2020-02-28T16:00:00.000-08:00") == 0);
    sz_release(s);
    s = sz_clock_zone(0, 1081);
    assert(strcmp(sz_string_cstr(s), "") == 0);
    sz_release(s);
    s = sz_clock_zone(0, -1081);
    assert(strcmp(sz_string_cstr(s), "") == 0);
    sz_release(s);
    s = sz_clock_zone(INT64_MAX, 1);
    assert(strcmp(sz_string_cstr(s), "") == 0);
    sz_release(s);
    s = sz_clock_zone(INT64_MIN, -1);
    assert(strcmp(sz_string_cstr(s), "") == 0);
    sz_release(s);
    s = sz_clock_zone(0, 330);
    {
      SzAdt *o = (SzAdt *)sz_clock_parse(s);
      assert(sz_adt_tag(o) == 1);
      assert(sz_unbox_i64(sz_adt_payload(o)) == 0);
      sz_release(o);
    }
    sz_release(s);
    {
      SzAdt *o = (SzAdt *)sz_clock_parse(NULL);
      assert(o);
      assert(sz_adt_tag(o) == 0);
      sz_release(o);
    }
  }

  /* Clock civil dates: UTC from epoch ms. */
  {
    SzString *s;
    assert(sz_clock_year(0) == 1970);
    assert(sz_clock_month(0) == 1);
    assert(sz_clock_day(0) == 1);
    assert(sz_clock_day_of_week(0) == 4);
    assert(sz_clock_year(-1) == 1969);
    assert(sz_clock_month(-1) == 12);
    assert(sz_clock_day(-1) == 31);
    assert(sz_clock_day_of_week(-1) == 3);
    assert(sz_clock_year(1582934400000) == 2020);
    assert(sz_clock_month(1582934400000) == 2);
    assert(sz_clock_day(1582934400000) == 29);
    assert(sz_clock_add_days(0, 1) == 86400000);
    assert(sz_clock_add_days(0, -1) == -86400000);
    assert(sz_clock_add_days(INT64_MAX, 1) == INT64_MAX);
    s = sz_clock_format_date(0);
    assert(strcmp(sz_string_cstr(s), "1970-01-01") == 0);
    sz_release(s);
    s = sz_clock_format_date(1582934400000);
    assert(strcmp(sz_string_cstr(s), "2020-02-29") == 0);
    sz_release(s);
  }

  /* Float helpers. */
  {
    int64_t bits;
    double x;
    SzString *s;
    SzAdt *r;
    x = -1.5;
    memcpy(&bits, &x, sizeof bits);
    bits = sz_float_abs(bits);
    memcpy(&x, &bits, sizeof x);
    assert(x == 1.5);
    x = 1.25;
    memcpy(&bits, &x, sizeof bits);
    assert(sz_float_round(bits) == 1);
    x = 1.5;
    memcpy(&bits, &x, sizeof bits);
    assert(sz_float_round(bits) == 2);
    x = -1.5;
    memcpy(&bits, &x, sizeof bits);
    assert(sz_float_round(bits) == -2);
    s = sz_float_to_str(bits);
    assert(strcmp(sz_string_cstr(s), "-1.5") == 0);
    sz_release(s);
    s = sz_string_from_cstr("1.5");
    r = sz_float_parse(s);
    sz_release(s);
    assert(sz_adt_tag(r) == 1);
    memcpy(&bits, sz_adt_payload(r), sizeof bits);
    memcpy(&x, &bits, sizeof x);
    assert(x == 1.5);
    sz_release(r);
    s = sz_string_from_cstr("nope");
    r = sz_float_parse(s);
    sz_release(s);
    assert(sz_adt_tag(r) == 0);
    sz_release(r);
    x = 1.5;
    memcpy(&bits, &x, sizeof bits);
    s = sz_float_format(bits, 2);
    assert(strcmp(sz_string_cstr(s), "1.50") == 0);
    sz_release(s);
    s = sz_float_format(bits, 7);
    assert(strcmp(sz_string_cstr(s), "") == 0);
    sz_release(s);
  }

  /* Store: fake filesystem keeps keys in `.scuzz/store.json`. */
  {
    SzString *key = sz_string_from_cstr("habit");
    SzString *val = sz_string_from_cstr("walk");
    SzString *empty = sz_string_from_cstr("");
    sz_testrt_install();
    r = sz_io_unsafe_run(sz_store_get(key));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "") == 0);
    r = sz_io_unsafe_run(sz_store_set(key, val));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_store_get(key));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "walk") == 0);
    r = sz_io_unsafe_run(sz_store_delete(key));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_store_get(key));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "") == 0);
    r = sz_io_unsafe_run(sz_store_get(empty));
    assert(!r.ok);
    sz_release(key);
    sz_release(val);
    sz_release(empty);
    sz_testrt_reset();
  }

  /* Shared Store: workspace keys stay separate from private tool keys. */
  {
    SzString *key = sz_string_from_cstr("shared.item");
    SzString *priv = sz_string_from_cstr("private");
    SzString *pub = sz_string_from_cstr("shared");
    char native_path[128];
    sz_testrt_install();
    r = sz_io_unsafe_run(sz_store_set(key, priv));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_store_set_shared(key, pub));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_store_get(key));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "private") == 0);
    r = sz_io_unsafe_run(sz_store_get_shared(key));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "shared") == 0);
    {
      SzString *key2 = sz_string_from_cstr("a.key");
      SzString *val2 = sz_string_from_cstr("first");
      SzList *xs;
      SzPair *pr;
      r = sz_io_unsafe_run(sz_store_set_shared(key2, val2));
      assert(r.ok);
      r = sz_io_unsafe_run(sz_store_list_shared());
      assert(r.ok);
      xs = (SzList *)r.value;
      assert(sz_list_len(xs) == 2);
      pr = (SzPair *)sz_list_head(xs);
      assert(strcmp(sz_string_cstr((SzString *)sz_pair_left(pr)), "a.key") == 0);
      assert(strcmp(sz_string_cstr((SzString *)sz_pair_right(pr)), "first") == 0);
      pr = (SzPair *)sz_list_head(sz_list_tail(xs));
      assert(strcmp(sz_string_cstr((SzString *)sz_pair_left(pr)), "shared.item") == 0);
      assert(strcmp(sz_string_cstr((SzString *)sz_pair_right(pr)), "shared") == 0);
      sz_release(xs);
      sz_release(key2);
      sz_release(val2);
    }
    {
      SzString *ak = sz_string_from_cstr("list.items");
      SzString *i1 = sz_string_from_cstr("1");
      SzString *i2 = sz_string_from_cstr("{\"x\":2}");
      SzString *bad = sz_string_from_cstr("not-json");
      SzString *raw;
      r = sz_io_unsafe_run(sz_store_append_shared(ak, i1));
      assert(r.ok);
      r = sz_io_unsafe_run(sz_store_append_shared(ak, i2));
      assert(r.ok);
      r = sz_io_unsafe_run(sz_store_append_shared(ak, bad));
      assert(r.ok);
      r = sz_io_unsafe_run(sz_store_get_shared(ak));
      assert(r.ok);
      raw = (SzString *)r.value;
      assert(strcmp(sz_string_cstr(raw), "[1,{\"x\":2},\"not-json\"]") == 0);
      sz_release(raw);
      sz_release(ak);
      sz_release(i1);
      sz_release(i2);
      sz_release(bad);
    }
    {
      SzString *doc = sz_string_from_cstr("{\"only.k\":\"v1\",\"flag\":true}");
      SzString *notObj = sz_string_from_cstr("[1,2]");
      SzString *badJson = sz_string_from_cstr("{broken");
      SzString *okKey = sz_string_from_cstr("only.k");
      SzList *pairs;
      r = sz_io_unsafe_run(sz_store_replace_shared(doc));
      assert(r.ok);
      r = sz_io_unsafe_run(sz_store_list_shared());
      assert(r.ok);
      pairs = (SzList *)r.value;
      assert(sz_list_len(pairs) == 2);
      sz_release(pairs);
      r = sz_io_unsafe_run(sz_store_get_shared(okKey));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "v1") == 0);
      r = sz_io_unsafe_run(sz_store_replace_shared(notObj));
      assert(!r.ok);
      r = sz_io_unsafe_run(sz_store_replace_shared(badJson));
      assert(!r.ok);
      r = sz_io_unsafe_run(sz_store_list_shared());
      assert(r.ok);
      pairs = (SzList *)r.value;
      assert(sz_list_len(pairs) == 2);
      sz_release(pairs);
      sz_release(doc);
      sz_release(notObj);
      sz_release(badJson);
      sz_release(okKey);
    }
    r = sz_io_unsafe_run(sz_store_delete_shared(key));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_store_get_shared(key));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "") == 0);
    sz_testrt_reset();

    snprintf(native_path, sizeof(native_path), "/tmp/sz-shared-store-%ld.json", (long)getpid());
    setenv("SCUZZ_OS_SHARED_STORE", native_path, 1);
    r = sz_io_unsafe_run(sz_store_set_shared(key, pub));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_store_get_shared(key));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "shared") == 0);
    r = sz_io_unsafe_run(sz_store_delete_shared(key));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_store_get_shared(key));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "") == 0);
    unlink(native_path);
    unsetenv("SCUZZ_OS_SHARED_STORE");
    sz_release(key);
    sz_release(priv);
    sz_release(pub);
  }

  /* Shared Store live lock: inner failure releases lock, concurrent child
   * processes keep all keys and deletes without lost whole-file updates. */
  {
    char lock_path[160];
    char native_path[128];
    SzString *key = sz_string_from_cstr("lock.failure.key");
    SzString *pub = sz_string_from_cstr("ok");
    FILE *f;
    int i, p;
    pid_t pids[4];
    int statuses[4];

    snprintf(native_path, sizeof(native_path), "/tmp/sz-shared-lock-%ld.json", (long)getpid());
    snprintf(lock_path, sizeof(lock_path), "%s.lock", native_path);
    unlink(native_path);
    unlink(lock_path);
    sz_testrt_reset();
    setenv("SCUZZ_OS_SHARED_STORE", native_path, 1);

    f = fopen(native_path, "w");
    assert(f);
    fputs("not json", f);
    fclose(f);
    r = sz_io_unsafe_run(sz_store_set_shared(key, pub));
    assert(!r.ok);
    sz_error_free(r.error);
    f = fopen(native_path, "w");
    assert(f);
    fputs("{}", f);
    fclose(f);
    r = sz_io_unsafe_run(sz_store_set_shared(key, pub));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_store_get_shared(key));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "ok") == 0);

    for (p = 0; p < 4; p++) {
      pid_t pid = fork();
      assert(pid >= 0);
      if (pid == 0) {
        int j;
        for (j = 0; j < 24; j++) {
          char kb[64], vb[64];
          SzString *ks, *vs;
          snprintf(kb, sizeof(kb), "child%d.k%d", p, j);
          snprintf(vb, sizeof(vb), "val-%d-%d", p, j);
          ks = sz_string_from_cstr(kb);
          vs = sz_string_from_cstr(vb);
          {
            SzIoResult sr = sz_io_unsafe_run(sz_store_set_shared(ks, vs));
            int ok = sr.ok;
            if (sr.value) sz_release(sr.value);
            if (!ok) sz_error_free(sr.error);
            sz_release(ks);
            sz_release(vs);
            if (!ok) _exit(2);
          }
        }
        for (j = 0; j < 6; j++) {
          char kb[64];
          SzString *ks;
          SzIoResult sr;
          snprintf(kb, sizeof(kb), "child%d.del%d", p, j);
          ks = sz_string_from_cstr(kb);
          sr = sz_io_unsafe_run(sz_store_set_shared(ks, pub));
          if (!sr.ok) _exit(3);
          sz_release(sr.value);
          sr = sz_io_unsafe_run(sz_store_delete_shared(ks));
          if (!sr.ok) _exit(4);
          sz_release(sr.value);
          sz_release(ks);
        }
        _exit(0);
      }
      pids[p] = pid;
    }
    for (i = 0; i < 4; i++) {
      assert(waitpid(pids[i], &statuses[i], 0) == pids[i]);
      assert(WIFEXITED(statuses[i]) && WEXITSTATUS(statuses[i]) == 0);
    }

    assert(access(lock_path, F_OK) == 0);
    r = sz_io_unsafe_run(sz_store_get_shared(key));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "ok") == 0);
    for (p = 0; p < 4; p++) {
      int j;
      for (j = 0; j < 24; j++) {
        char kb[64], vb[64];
        SzString *ks;
        snprintf(kb, sizeof(kb), "child%d.k%d", p, j);
        snprintf(vb, sizeof(vb), "val-%d-%d", p, j);
        ks = sz_string_from_cstr(kb);
        r = sz_io_unsafe_run(sz_store_get_shared(ks));
        assert(r.ok);
        assert(strcmp(sz_string_cstr((SzString *)r.value), vb) == 0);
        sz_release(r.value);
        sz_release(ks);
      }
      for (j = 0; j < 6; j++) {
        char kb[64];
        SzString *ks;
        snprintf(kb, sizeof(kb), "child%d.del%d", p, j);
        ks = sz_string_from_cstr(kb);
        r = sz_io_unsafe_run(sz_store_get_shared(ks));
        assert(r.ok);
        assert(strcmp(sz_string_cstr((SzString *)r.value), "") == 0);
        sz_release(r.value);
        sz_release(ks);
      }
    }

    {
      SzList *xs;
      SzPair *pr;
    f = fopen(native_path, "w");
    assert(f);
    fputs("corrupt-not-json{", f);
    fclose(f);
    r = sz_io_unsafe_run(sz_store_set_shared(key, pub));
    assert(!r.ok);
    sz_error_free(r.error);
    r = sz_io_unsafe_run(sz_store_append_shared(key, pub));
    assert(!r.ok);
    sz_error_free(r.error);
    f = fopen(native_path, "r");
    assert(f);
    {
      char cbuf[64] = {0};
      size_t cn = fread(cbuf, 1, sizeof(cbuf) - 1, f);
      fclose(f);
      assert(cn == strlen("corrupt-not-json{"));
      assert(strcmp(cbuf, "corrupt-not-json{") == 0);
    }
      f = fopen(native_path, "w");
      assert(f);
      fputs("{\"z\":2,\"a\":\"x\",\"m\":[1,2]}", f);
      fclose(f);
      r = sz_io_unsafe_run(sz_store_list_shared());
      assert(r.ok);
      xs = (SzList *)r.value;
      assert(sz_list_len(xs) == 3);
      pr = (SzPair *)sz_list_head(xs);
      assert(strcmp(sz_string_cstr((SzString *)sz_pair_left(pr)), "a") == 0);
      assert(strcmp(sz_string_cstr((SzString *)sz_pair_right(pr)), "x") == 0);
      pr = (SzPair *)sz_list_head(sz_list_tail(xs));
      assert(strcmp(sz_string_cstr((SzString *)sz_pair_left(pr)), "m") == 0);
      assert(strcmp(sz_string_cstr((SzString *)sz_pair_right(pr)), "[1,2]") == 0);
      pr = (SzPair *)sz_list_head(sz_list_tail(sz_list_tail(xs)));
      assert(strcmp(sz_string_cstr((SzString *)sz_pair_left(pr)), "z") == 0);
      assert(strcmp(sz_string_cstr((SzString *)sz_pair_right(pr)), "2") == 0);
      sz_release(xs);
      unlink(native_path);
      r = sz_io_unsafe_run(sz_store_list_shared());
      assert(r.ok);
      assert(sz_list_len((SzList *)r.value) == 0);
      sz_release(r.value);
    }
    unlink(native_path);
    unlink(lock_path);
    unsetenv("SCUZZ_OS_SHARED_STORE");
    sz_release(key);
    sz_release(pub);
  }

  /* TestRuntime: fake clock sleep without wall wait */
  {
    int64_t t0, t1;
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    sz_testrt_install();
    sz_testrt_net_stub("http://example.test/ping", "pong");
    t0 = sz_testrt_clock_now_ms();
    r = sz_io_unsafe_run(sz_io_sleep_ms(1000));
    assert(r.ok);
    t1 = sz_testrt_clock_now_ms();
    assert(t1 == t0 + 1000);

    {
      int64_t saved = sz_testrt_clock_now_ms();
      r = sz_io_unsafe_run(sz_io_sleep_ms(INT64_MAX));
      assert(r.ok);
      assert(sz_testrt_clock_now_ms() == INT64_MAX);
      sz_testrt_clock_install(saved);
    }

    r = sz_io_unsafe_run(sz_clock_real_time());
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == sz_testrt_clock_now_ms());

    /* Parked poller must not freeze fake-clock sleepers. */
    {
      int fds[2];
      struct timespec w0, w1;
      int64_t ct0, ct1;
      long wall_ms;
      assert(pipe(fds) == 0);
      ct0 = sz_testrt_clock_now_ms();
      clock_gettime(CLOCK_MONOTONIC, &w0);
      r = sz_io_unsafe_run(race_drop(
          sz_io_poll_readable(fds[0]),
          fm_drop(sz_io_sleep_ms(50), after_sleep_tag,
                  (void *)(intptr_t)50)));
      clock_gettime(CLOCK_MONOTONIC, &w1);
      assert(r.ok);
      assert((intptr_t)r.value == 50);
      ct1 = sz_testrt_clock_now_ms();
      assert(ct1 == ct0 + 50);
      wall_ms = (long)((w1.tv_sec - w0.tv_sec) * 1000L +
                       (w1.tv_nsec - w0.tv_nsec) / 1000000L);
      assert(wall_ms < 25);
      close(fds[0]);
      close(fds[1]);
    }

    r = sz_io_unsafe_run(sz_random_next_int(10));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) >= 0 && sz_unbox_i64(r.value) < 10);
    sz_release(r.value);

    {
      char first[37];
      const char *s;
      sz_testrt_random_install(1);
      r = sz_io_unsafe_run(sz_uuid_v4());
      assert(r.ok);
      s = sz_string_cstr(r.value);
      assert(strlen(s) == 36);
      assert(s[8] == '-' && s[13] == '-' && s[18] == '-' && s[23] == '-');
      assert(s[14] == '4');
      assert(s[19] == '8' || s[19] == '9' || s[19] == 'a' || s[19] == 'b');
      memcpy(first, s, 37);
      sz_release(r.value);
      sz_testrt_random_install(1);
      r = sz_io_unsafe_run(sz_uuid_v4());
      assert(r.ok);
      assert(strcmp(sz_string_cstr(r.value), first) == 0);
      sz_release(r.value);
      r = sz_io_unsafe_run(sz_uuid_v4());
      assert(r.ok);
      assert(strcmp(sz_string_cstr(r.value), first) != 0);
      sz_release(r.value);
    }

    {
      int i;
      int saw_hi = 0;
      int64_t bound = (int64_t)1 << 40;
      for (i = 0; i < 64; i++) {
        r = sz_io_unsafe_run(sz_random_next_int(bound));
        assert(r.ok);
        assert(sz_unbox_i64(r.value) >= 0 && sz_unbox_i64(r.value) < bound);
        if (sz_unbox_i64(r.value) >= ((int64_t)1 << 31))
          saw_hi = 1;
        sz_release(r.value);
      }
      assert(saw_hi);
    }

    {
      int64_t a[32];
      int64_t b[32];
      int i;
      int alt;
      sz_testrt_random_install(42);
      for (i = 0; i < 32; i++) {
        r = sz_io_unsafe_run(sz_random_next_int(2));
        assert(r.ok);
        a[i] = sz_unbox_i64(r.value);
        assert(a[i] == 0 || a[i] == 1);
        sz_release(r.value);
      }
      alt = 1;
      for (i = 1; i < 32; i++) {
        if (a[i] == a[i - 1])
          alt = 0;
      }
      assert(!alt);
      sz_testrt_random_install(42);
      for (i = 0; i < 32; i++) {
        r = sz_io_unsafe_run(sz_random_next_int(2));
        assert(r.ok);
        b[i] = sz_unbox_i64(r.value);
        sz_release(r.value);
        assert(b[i] == a[i]);
      }
    }

    /* Degenerate bound: only 0 is in [0, 1). The lo < lim branch is always
     * taken and the rejection threshold computes to 0. */
    {
      int i;
      sz_testrt_random_install(5);
      for (i = 0; i < 8; i++) {
        r = sz_io_unsafe_run(sz_random_next_int(1));
        assert(r.ok);
        assert(sz_unbox_i64(r.value) == 0);
        sz_release(r.value);
      }
    }

    /* Bound 2^63-1: Lemire rejects about half of all draws. Small bounds
     * never reach the rejection loop; this one must. */
    {
      int i;
      int saw_hi = 0;
      int saw_lo = 0;
      sz_testrt_random_install(7);
      for (i = 0; i < 512; i++) {
        int64_t v;
        r = sz_io_unsafe_run(sz_random_next_int(INT64_MAX));
        assert(r.ok);
        v = sz_unbox_i64(r.value);
        assert(v >= 0 && v < INT64_MAX);
        if (v >= ((int64_t)1 << 62))
          saw_hi = 1;
        else
          saw_lo = 1;
        sz_release(r.value);
      }
      assert(saw_hi && saw_lo);
    }

    /* Chi-square over 16 buckets with a fixed fake seed. Catches gross
     * bias. The value is deterministic; 37.7 is the 0.999 quantile for
     * 15 degrees of freedom. */
    {
      int64_t buckets[16];
      int i;
      double chi2 = 0.0;
      sz_testrt_random_install(99);
      for (i = 0; i < 16; i++)
        buckets[i] = 0;
      for (i = 0; i < 16000; i++) {
        r = sz_io_unsafe_run(sz_random_next_int(16));
        assert(r.ok);
        buckets[sz_unbox_i64(r.value)]++;
        sz_release(r.value);
      }
      for (i = 0; i < 16; i++) {
        double d = (double)(buckets[i] - 1000);
        chi2 += d * d / 1000.0;
      }
      assert(chi2 < 37.7);
    }

    /* Install/reset cycles: the fake stream restarts deterministically,
     * and the live stream still works after a reset. The live draws seed
     * from /dev/urandom; only the range is pinned. */
    {
      int64_t a0;
      int64_t a1;
      sz_testrt_random_install(1234);
      r = sz_io_unsafe_run(sz_random_next_int((int64_t)1 << 32));
      assert(r.ok);
      a0 = sz_unbox_i64(r.value);
      sz_release(r.value);
      r = sz_io_unsafe_run(sz_random_next_int((int64_t)1 << 32));
      assert(r.ok);
      a1 = sz_unbox_i64(r.value);
      sz_release(r.value);
      sz_testrt_random_reset_live();
      r = sz_io_unsafe_run(sz_random_next_int(10));
      assert(r.ok);
      assert(sz_unbox_i64(r.value) >= 0 && sz_unbox_i64(r.value) < 10);
      sz_release(r.value);
      r = sz_io_unsafe_run(sz_random_next_int(INT64_MAX));
      assert(r.ok);
      assert(sz_unbox_i64(r.value) >= 0 && sz_unbox_i64(r.value) < INT64_MAX);
      sz_release(r.value);
      sz_testrt_random_install(1234);
      r = sz_io_unsafe_run(sz_random_next_int((int64_t)1 << 32));
      assert(r.ok);
      assert(sz_unbox_i64(r.value) == a0);
      sz_release(r.value);
      r = sz_io_unsafe_run(sz_random_next_int((int64_t)1 << 32));
      assert(r.ok);
      assert(sz_unbox_i64(r.value) == a1);
      sz_release(r.value);
    }

    r = sz_io_unsafe_run(sz_random_next_int(0));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "bound <= 0") != NULL);
    sz_error_free(r.error);
    r = sz_io_unsafe_run(sz_random_next_int(-3));
    assert(!r.ok);
    sz_error_free(r.error);

    sz_alloc_stats(&base_bytes, &base_count);
    r = sz_io_unsafe_run(sz_random_next_int(10));
    assert(r.ok);
    sz_release(r.value);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    r = sz_io_unsafe_run(sz_fs_mkdirs(sz_string_from_cstr("a")));
    assert(r.ok);
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("a/b.txt"), sz_string_from_cstr("mem")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr("a/b.txt")));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "mem") == 0);
    sz_release(r.value);
    r = sz_io_unsafe_run(sz_io_sleep_ms(50));
    assert(r.ok);
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("a/b.txt"), sz_string_from_cstr("poll")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr("a/b.txt")));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "poll") == 0);
    sz_release(r.value);

    r = sz_io_unsafe_run(sz_fs_mkdirs(sz_string_from_cstr("tree/a")));
    assert(r.ok);
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("tree/a/x.txt"), sz_string_from_cstr("w")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_walk(sz_string_from_cstr("tree")));
    assert(r.ok);
    {
      SzList *xs = (SzList *)r.value;
      int saw_dir = 0;
      int saw_file = 0;
      while (xs && !sz_list_is_empty(xs)) {
        SzPair *ent = (SzPair *)sz_list_head(xs);
        SzString *name = (SzString *)sz_pair_left(ent);
        int64_t is_dir = sz_unbox_i64(sz_pair_right(ent));
        if (strcmp(sz_string_cstr(name), "a") == 0) {
          saw_dir = 1;
          assert(is_dir == 1);
        }
        if (strcmp(sz_string_cstr(name), "a/x.txt") == 0) {
          saw_file = 1;
          assert(is_dir == 0);
        }
        xs = sz_list_tail(xs);
      }
      assert(saw_dir);
      assert(saw_file);
    }
    r = sz_io_unsafe_run(
        sz_fs_rename(sz_string_from_cstr("tree/a"), sz_string_from_cstr("tree/b")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr("tree/b/x.txt")));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "w") == 0);
    sz_release(r.value);
    r = sz_io_unsafe_run(
        sz_fs_rename(sz_string_from_cstr("tree/b/x.txt"),
                     sz_string_from_cstr("missing/z.txt")));
    assert(!r.ok);
    sz_error_free(r.error);
    r = sz_io_unsafe_run(sz_fs_write(sz_string_from_cstr("tree/b/clash.txt"),
                                    sz_string_from_cstr("c")));
    assert(r.ok);
    r = sz_io_unsafe_run(
        sz_fs_rename(sz_string_from_cstr("tree/b/x.txt"),
                     sz_string_from_cstr("tree/b/clash.txt")));
    assert(!r.ok);
    sz_error_free(r.error);
    r = sz_io_unsafe_run(sz_fs_delete(sz_string_from_cstr("tree")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_exists(sz_string_from_cstr("tree")));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);
    r = sz_io_unsafe_run(sz_fs_delete(sz_string_from_cstr("missing-del")));
    assert(!r.ok);
    sz_error_free(r.error);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *file = sz_string_from_cstr("a/b.txt");
      SzString *dir = sz_string_from_cstr("a");
      r = sz_io_unsafe_run(sz_fs_read(file));
      assert(r.ok);
      sz_release(r.value);
      r = sz_io_unsafe_run(sz_fs_list(dir));
      assert(r.ok);
      sz_release(r.value);
      r = sz_io_unsafe_run(sz_fs_walk(dir));
      assert(r.ok);
      sz_release(r.value);
      r = sz_io_unsafe_run(sz_fs_mkdirs(dir));
      assert(r.ok);
      r = sz_io_unsafe_run(sz_fs_canonicalize(dir));
      assert(r.ok);
      sz_release(r.value);
      sz_release(file);
      sz_release(dir);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("missing/x.txt"), sz_string_from_cstr("z")));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "no parent") != NULL);
    sz_error_free(r.error);
    assert(access("missing/x.txt", F_OK) != 0);
    assert(access("missing", F_OK) != 0);

    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("not-a-dir"), sz_string_from_cstr("x")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_mkdirs(sz_string_from_cstr("not-a-dir")));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "path is file (mem)") !=
               NULL);
    sz_error_free(r.error);

    {
      char deep[1024];
      size_t n = 0;
      int i;
      for (i = 0; i < 260; i++) {
        if (i)
          deep[n++] = '/';
        deep[n++] = 'a';
      }
      deep[n] = '\0';
      r = sz_io_unsafe_run(sz_fs_canonicalize(sz_string_from_cstr(deep)));
      assert(!r.ok);
      assert(r.error &&
             strstr(sz_string_cstr(r.error->message), "path too deep") != NULL);
      sz_error_free(r.error);
      r = sz_io_unsafe_run(
          sz_fs_write(sz_string_from_cstr(deep), sz_string_from_cstr("z")));
      assert(!r.ok);
      assert(r.error &&
             strstr(sz_string_cstr(r.error->message), "path too deep") != NULL);
      sz_error_free(r.error);
      r = sz_io_unsafe_run(sz_fs_mkdirs(sz_string_from_cstr(deep)));
      assert(!r.ok);
      assert(r.error &&
             strstr(sz_string_cstr(r.error->message), "path too deep") != NULL);
      sz_error_free(r.error);
    }

    r = sz_io_unsafe_run(sz_fs_mkdirs(sz_string_from_cstr("")));
    assert(r.ok);
    expect_fs_refused_root("./");
    expect_fs_refused_root("/.");
    expect_fs_refused_root("..");
    r = sz_io_unsafe_run(sz_fs_mkdirs(sz_string_from_cstr("a")));
    assert(r.ok);
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("a/./b.txt"), sz_string_from_cstr("dot")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr("a/b.txt")));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "dot") == 0);
    sz_release(r.value);
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("a/x"), sz_string_from_cstr("up")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr("a/../a/x")));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "up") == 0);
    sz_release(r.value);
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("a/./b"), sz_string_from_cstr("leaf")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_list(sz_string_from_cstr("a")));
    assert(r.ok);
    {
      SzList *xs = (SzList *)r.value;
      int saw_b = 0;
      while (xs && !sz_list_is_empty(xs)) {
        SzPair *ent = (SzPair *)sz_list_head(xs);
        SzString *name = (SzString *)sz_pair_left(ent);
        if (strcmp(sz_string_cstr(name), "b") == 0)
          saw_b = 1;
        xs = sz_list_tail(xs);
      }
      assert(saw_b);
      sz_release(r.value);
    }

    r = sz_io_unsafe_run(
        sz_net_http_get(sz_string_from_cstr("http://example.test/ping"), NULL));
    assert(r.ok);
    assert(strcmp(http_resp_body_cstr(r.value), "pong") == 0);
    assert(http_resp_status(r.value) == 200);
    sz_release(r.value);

    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *url = sz_string_from_cstr("http://example.test/ping");
      r = sz_io_unsafe_run(sz_net_http_get(url, NULL));
      sz_release(url);
      assert(r.ok);
      sz_release(r.value);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_testrt_net_inject_request("/hello");
    r = sz_io_unsafe_run(sz_net_serve_once(8080, serve_path_ok, NULL));
    assert(r.ok);
    assert(strcmp(sz_testrt_net_last_serve_body(), "ok:/hello") == 0);

    sz_testrt_net_set_last_serve_body(NULL);
    sz_alloc_stats(&base_bytes, &base_count);
    sz_testrt_net_inject_request("/hello");
    r = sz_io_unsafe_run(sz_net_serve_once(8080, serve_path_ok, NULL));
    assert(r.ok);
    sz_testrt_net_set_last_serve_body(NULL);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    sz_testrt_net_inject_request("/a");
    sz_testrt_net_queue_request("/b");
    r = sz_io_unsafe_run(race_drop(sz_net_serve(8080, serve_path_ok, NULL),
                                   sz_io_sleep_ms(20)));
    assert(r.ok);
    assert(strcmp(sz_testrt_net_last_serve_body(), "ok:/b") == 0);
    assert(sz_testrt_net_serve_pending() == 0);

    sz_testrt_net_set_last_serve_body(NULL);
    sz_alloc_stats(&base_bytes, &base_count);
    sz_testrt_net_inject_request("/a");
    sz_testrt_net_queue_request("/b");
    r = sz_io_unsafe_run(race_drop(sz_net_serve(8080, serve_path_ok, NULL),
                                   sz_io_sleep_ms(20)));
    assert(r.ok);
    sz_testrt_net_set_last_serve_body(NULL);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);

    g_serve_fail_n = 0;
    sz_testrt_net_inject_request("/a");
    sz_testrt_net_queue_request("/b");
    r = sz_io_unsafe_run(race_drop(sz_net_serve(8080, serve_fail_then_ok, NULL),
                                   sz_io_sleep_ms(20)));
    assert(r.ok);
    assert(strcmp(sz_testrt_net_last_serve_body(), "ok:/b") == 0);

    /* Persistent serve: many rounds must not grow the continuation stack. */
    g_serve_rounds = 0;
    memset(g_serve_bytes, 0, sizeof g_serve_bytes);
    memset(g_serve_count, 0, sizeof g_serve_count);
    memset(g_serve_raw, 0, sizeof g_serve_raw);
    memset(g_serve_io, 0, sizeof g_serve_io);
    sz_testrt_net_set_last_serve_body(NULL);
    sz_testrt_net_inject_request("/x");
    r = sz_io_unsafe_run(race_drop(sz_net_serve(8080, serve_leak_ok, NULL),
                                   sz_io_sleep_ms(20)));
    assert(r.ok);
    assert(g_serve_rounds == SERVE_LEAK_N);
    assert(g_serve_count[1] <= g_serve_count[0] + 2);
    assert(g_serve_raw[1] <= g_serve_raw[0] + 2);
    assert(g_serve_io[1] <= g_serve_io[0] + 2);
    assert(g_serve_bytes[1] <= g_serve_bytes[0] + 256);
    sz_testrt_net_set_last_serve_body(NULL);

    sz_testrt_net_inject_request("/");
    r = sz_io_unsafe_run(sz_net_serve((int64_t)((1ULL << 32) | 8080),
                                     serve_path_ok, NULL));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "port must be 1..65535") !=
               NULL);
    sz_error_free(r.error);

    sz_testrt_net_inject_request("/");
    r = sz_io_unsafe_run(sz_net_serve(-4294967216LL, serve_path_ok, NULL));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "port must be 1..65535") !=
               NULL);
    sz_error_free(r.error);

    /* Virtual Net: loopback httpGet parks on a mailbox; serveOnce parks on
     * accept. Stubs still win. Injects stay ghost requests. */
    {
      int64_t port = 0;
      char path[64];
      SzPair *pair;
      SzString *url;
      char *inj;

      while ((inj = sz_testrt_net_pop_request()) != NULL)
        sz_free(inj);

      assert(sz_testrt_net_parse_loopback("http://127.0.0.1:8080/ping", &port,
                                         path, sizeof path) == 1);
      assert(port == 8080);
      assert(strcmp(path, "/ping") == 0);
      assert(sz_testrt_net_parse_loopback("http://localhost/x", &port, path,
                                         sizeof path) == 1);
      assert(port == 80);
      assert(strcmp(path, "/x") == 0);
      assert(sz_testrt_net_parse_loopback("http://[::1]:9/a", &port, path,
                                         sizeof path) == 1);
      assert(port == 9);
      assert(strcmp(path, "/a") == 0);
      assert(sz_testrt_net_parse_loopback("http://example.test/x", &port, path,
                                         sizeof path) == 0);
      assert(sz_testrt_net_parse_loopback("https://127.0.0.1/x", &port, path,
                                         sizeof path) == 1);
      assert(port == 443);
      assert(strcmp(path, "/x") == 0);
      assert(sz_testrt_net_parse_loopback("http://127.0.0.1:99999/x", &port,
                                         path, sizeof path) == 0);

      sz_testrt_net_set_last_serve_body(NULL);
      url = sz_string_from_cstr("http://127.0.0.1:8080/ping");
      r = sz_io_unsafe_run(both_drop(sz_net_serve_once(8080, serve_path_ok, NULL),
                                    sz_net_http_get(url, NULL)));
      sz_release(url);
      assert(r.ok);
      pair = (SzPair *)r.value;
      assert(pair && pair->right);
      assert(strcmp(http_resp_body_cstr(pair->right), "ok:/ping") == 0);
      assert(http_resp_status(pair->right) == 200);
      assert(strcmp(sz_testrt_net_last_serve_body(), "ok:/ping") == 0);
      assert(sz_testrt_net_serve_pending() == 0);
      sz_pair_free(pair);

      sz_testrt_net_set_last_serve_body(NULL);
      url = sz_string_from_cstr("http://127.0.0.1:8080?cursor=a%2Fb#page");
      r = sz_io_unsafe_run(both_drop(sz_net_serve_once(8080, serve_path_ok, NULL),
                                    sz_net_http_get(url, NULL)));
      sz_release(url);
      assert(r.ok);
      pair = (SzPair *)r.value;
      assert(pair && pair->right);
      assert(strcmp(http_resp_body_cstr(pair->right), "ok:/?cursor=a%2Fb") == 0);
      assert(http_resp_status(pair->right) == 200);
      assert(strcmp(sz_testrt_net_last_serve_body(), "ok:/?cursor=a%2Fb") == 0);
      assert(sz_testrt_net_serve_pending() == 0);
      sz_pair_free(pair);

      sz_testrt_net_set_last_serve_body(NULL);
      url = sz_string_from_cstr("http://127.0.0.1:8080/pong");
      r = sz_io_unsafe_run(both_drop(sz_net_http_get(url, NULL),
                                    sz_net_serve_once(8080, serve_path_ok, NULL)));
      sz_release(url);
      assert(r.ok);
      pair = (SzPair *)r.value;
      assert(pair && pair->left);
      assert(strcmp(http_resp_body_cstr(pair->left), "ok:/pong") == 0);
      assert(http_resp_status(pair->left) == 200);
      sz_pair_free(pair);

      sz_testrt_net_set_last_serve_body(NULL);
      url = sz_string_from_cstr("http://localhost:8080/hi");
      r = sz_io_unsafe_run(both_drop(sz_net_serve_once(8080, serve_path_ok, NULL),
                                    sz_net_http_get(url, NULL)));
      sz_release(url);
      assert(r.ok);
      pair = (SzPair *)r.value;
      assert(pair && pair->right);
      assert(strcmp(http_resp_body_cstr(pair->right), "ok:/hi") == 0);
      sz_pair_free(pair);

      sz_testrt_net_set_last_serve_body(NULL);
      url = sz_string_from_cstr("http://[::1]:8080/v6");
      r = sz_io_unsafe_run(both_drop(sz_net_serve_once(8080, serve_path_ok, NULL),
                                    sz_net_http_get(url, NULL)));
      sz_release(url);
      assert(r.ok);
      pair = (SzPair *)r.value;
      assert(pair && pair->right);
      assert(strcmp(http_resp_body_cstr(pair->right), "ok:/v6") == 0);
      sz_pair_free(pair);

      sz_testrt_net_set_last_serve_body(NULL);
      url = sz_string_from_cstr("http://127.0.0.1:8080/nope");
      r = sz_io_unsafe_run(both_drop(sz_net_serve_once(8080, serve_not_found, NULL),
                                    sz_net_http_get(url, NULL)));
      sz_release(url);
      assert(r.ok);
      pair = (SzPair *)r.value;
      assert(pair && pair->right);
      assert(http_resp_status(pair->right) == 404);
      assert(strcmp(http_resp_body_cstr(pair->right), "missing") == 0);
      assert(strcmp(http_resp_hdr(pair->right, "X-Trace"), "miss") == 0);
      sz_pair_free(pair);

      sz_testrt_net_set_last_serve_body(NULL);
      url = sz_string_from_cstr("https://127.0.0.1:8082/ping");
      r = sz_io_unsafe_run(both_drop(sz_net_serve_once_tls(8082, serve_path_ok, NULL),
                                    sz_net_http_get(url, NULL)));
      sz_release(url);
      assert(r.ok);
      pair = (SzPair *)r.value;
      assert(pair && pair->right);
      assert(strcmp(http_resp_body_cstr(pair->right), "ok:/ping") == 0);
      assert(http_resp_status(pair->right) == 200);
      sz_pair_free(pair);

      sz_testrt_net_stub("http://127.0.0.1:8080/stub", "from-stub");
      url = sz_string_from_cstr("http://127.0.0.1:8080/stub");
      r = sz_io_unsafe_run(sz_net_http_get(url, NULL));
      sz_release(url);
      assert(r.ok);
      assert(strcmp(http_resp_body_cstr(r.value), "from-stub") == 0);
      assert(http_resp_status(r.value) == 200);
      sz_release(r.value);

      sz_testrt_net_set_last_serve_body(NULL);
      sz_alloc_stats(&base_bytes, &base_count);
      url = sz_string_from_cstr("http://127.0.0.1:8080/leak");
      r = sz_io_unsafe_run(both_drop(sz_net_serve_once(8080, serve_path_ok, NULL),
                                    sz_net_http_get(url, NULL)));
      sz_release(url);
      assert(r.ok);
      sz_pair_free((SzPair *)r.value);
      sz_testrt_net_set_last_serve_body(NULL);
      sz_alloc_stats(&live_bytes, &live_count);
      assert(live_count == base_count);
      assert(live_bytes == base_bytes);
    }

    /* HTTP verbs, HTTPS stubs, TCP, and UDP under TestRuntime. */
    {
      SzString *url;
      SzString *body;
      SzPair *pair;
      SzNetSock *ln;
      SzNetSock *a;
      SzNetSock *b;
      sz_testrt_net_stub("http://example.test/post", "posted");
      url = sz_string_from_cstr("http://example.test/post");
      body = sz_string_from_cstr("abc");
      r = sz_io_unsafe_run(sz_net_http_post(url, NULL, body));
      assert(r.ok);
      assert(strcmp(http_resp_body_cstr(r.value), "posted") == 0);
      sz_release(url);
      sz_release(body);
      sz_release(r.value);

      sz_testrt_net_stub("https://example.test/s", "tls-ok");
      url = sz_string_from_cstr("https://example.test/s");
      r = sz_io_unsafe_run(sz_net_http_get(url, NULL));
      assert(r.ok);
      assert(strcmp(http_resp_body_cstr(r.value), "tls-ok") == 0);
      sz_release(url);
      sz_release(r.value);

      url = sz_string_from_cstr("http://127.0.0.1:8080/echo");
      body = sz_string_from_cstr("xyz");
      r = sz_io_unsafe_run(both_drop(sz_net_serve_once(8080, serve_echo_req, NULL),
                                    sz_net_http_post(url, NULL, body)));
      assert(r.ok);
      pair = (SzPair *)r.value;
      assert(pair && pair->right);
      assert(strcmp(http_resp_body_cstr(pair->right), "POST:/echo:xyz") == 0);
      sz_release(url);
      sz_release(body);
      sz_pair_free(pair);

      url = sz_string_from_cstr("http://127.0.0.1:8080/h");
      r = sz_io_unsafe_run(both_drop(sz_net_serve_once(8080, serve_echo_req, NULL),
                                    sz_net_http_head(url, NULL)));
      assert(r.ok);
      pair = (SzPair *)r.value;
      assert(pair && pair->right);
      assert(strcmp(http_resp_body_cstr(pair->right), "HEAD:/h:") == 0);
      sz_release(url);
      sz_pair_free(pair);

      r = sz_io_unsafe_run(sz_net_tcp_listen(19091));
      assert(r.ok);
      ln = (SzNetSock *)r.value;
      {
        SzString *host = sz_string_from_cstr("127.0.0.1");
        r = sz_io_unsafe_run(both_drop(sz_net_tcp_accept(ln),
                                      sz_net_tcp_connect(host, 19091)));
        sz_release(host);
        assert(r.ok);
        pair = (SzPair *)r.value;
        a = (SzNetSock *)pair->left;
        b = (SzNetSock *)pair->right;
        sz_retain(a);
        sz_retain(b);
        sz_pair_free(pair);
        body = sz_string_from_cstr("hi");
        r = sz_io_unsafe_run(sz_net_tcp_write(b, body));
        assert(r.ok);
        sz_release(body);
        r = sz_io_unsafe_run(sz_net_tcp_read(a, 8));
        assert(r.ok);
        assert(strcmp(sz_string_cstr((SzString *)r.value), "hi") == 0);
        sz_release(r.value);
        {
          char blob[32];
          SzString *body32;
          memset(blob, 'x', 32);
          body32 = sz_string_from_bytes(blob, 32);
          r = sz_io_unsafe_run(both_drop(sz_net_tcp_read(a, 8),
                                        sz_net_tcp_write(b, body32)));
          sz_release(body32);
          assert(r.ok);
          pair = (SzPair *)r.value;
          assert(sz_string_len((SzString *)pair->left) == 8);
          sz_pair_free(pair);
          r = sz_io_unsafe_run(sz_net_tcp_read(a, 24));
          assert(r.ok);
          assert(sz_string_len((SzString *)r.value) == 24);
          sz_release(r.value);
        }
        {
          char *blob = (char *)malloc(10000);
          SzString *big;
          assert(blob);
          memset(blob, 'y', 10000);
          big = sz_string_from_bytes(blob, 10000);
          free(blob);
          r = sz_io_unsafe_run(sz_net_tcp_write(b, big));
          sz_release(big);
          assert(r.ok);
          r = sz_io_unsafe_run(sz_net_tcp_read(a, 10000));
          assert(r.ok);
          assert(sz_string_len((SzString *)r.value) == 10000);
          sz_release(r.value);
        }
        /* Writer close must deliver buffered bytes, including a parked read. */
        {
          SzString *end = sz_string_from_cstr("end");
          r = sz_io_unsafe_run(both_drop(
              sz_net_tcp_read(a, 8),
              fm_drop(sz_net_tcp_write(b, end), tcp_close_sock, b)));
          sz_release(end);
          assert(r.ok);
          pair = (SzPair *)r.value;
          assert(strcmp(sz_string_cstr((SzString *)pair->left), "end") == 0);
          sz_pair_free(pair);
        }
        r = sz_io_unsafe_run(sz_net_tcp_close(a));
        assert(r.ok);
        r = sz_io_unsafe_run(sz_net_tcp_close(ln));
        assert(r.ok);
        sz_release(a);
        sz_release(b);
        sz_release(ln);
      }

      r = sz_io_unsafe_run(sz_net_udp_bind(19092));
      assert(r.ok);
      a = (SzNetSock *)r.value;
      r = sz_io_unsafe_run(sz_net_udp_bind(19093));
      assert(r.ok);
      b = (SzNetSock *)r.value;
      {
        SzString *host = sz_string_from_cstr("127.0.0.1");
        SzString *msg = sz_string_from_cstr("ping");
        r = sz_io_unsafe_run(sz_net_udp_send(a, host, 19093, msg));
        assert(r.ok);
        sz_release(host);
        sz_release(msg);
        r = sz_io_unsafe_run(sz_net_udp_recv(b, 32));
        assert(r.ok);
        pair = (SzPair *)r.value;
        {
          SzPair *inner = (SzPair *)pair->right;
          assert(strcmp(sz_string_cstr((SzString *)inner->right), "ping") == 0);
          assert(sz_unbox_i64(inner->left) == 19092);
        }
        sz_pair_free(pair);
        {
          SzString *host = sz_string_from_cstr("127.0.0.1");
          SzString *ma = sz_string_from_cstr("a");
          SzString *mb = sz_string_from_cstr("b");
          r = sz_io_unsafe_run(sz_net_udp_send(a, host, 19093, ma));
          assert(r.ok);
          r = sz_io_unsafe_run(sz_net_udp_send(a, host, 19093, mb));
          assert(r.ok);
          sz_release(ma);
          sz_release(mb);
          r = sz_io_unsafe_run(sz_net_udp_recv(b, 32));
          assert(r.ok);
          pair = (SzPair *)r.value;
          assert(strcmp(sz_string_cstr((SzString *)((SzPair *)pair->right)->right),
                        "a") == 0);
          sz_pair_free(pair);
          r = sz_io_unsafe_run(sz_net_udp_recv(b, 32));
          assert(r.ok);
          pair = (SzPair *)r.value;
          assert(strcmp(sz_string_cstr((SzString *)((SzPair *)pair->right)->right),
                        "b") == 0);
          sz_pair_free(pair);
          {
            SzString *bad = sz_string_from_cstr("nope");
            SzString *msg = sz_string_from_cstr("x");
            r = sz_io_unsafe_run(sz_net_udp_send(a, bad, 19093, msg));
            assert(!r.ok);
            assert(r.error &&
                   strstr(sz_string_cstr(r.error->message), "IP literal") != NULL);
            sz_error_free(r.error);
            sz_release(bad);
            bad = sz_string_from_cstr("::1");
            r = sz_io_unsafe_run(sz_net_udp_send(a, bad, 19093, msg));
            assert(!r.ok);
            assert(r.error &&
                   strstr(sz_string_cstr(r.error->message), "send failed") != NULL);
            sz_error_free(r.error);
            sz_release(bad);
            sz_release(msg);
          }
          sz_release(host);
        }
        r = sz_io_unsafe_run(sz_net_udp_close(a));
        assert(r.ok);
        r = sz_io_unsafe_run(sz_net_udp_close(b));
        assert(r.ok);
        sz_release(a);
        sz_release(b);
      }
    }

    /* Console: argv override, stdin feed, println capture (+ echo) */
    {
      char *argv[] = {"x", "y"};
      sz_testrt_sys_set_args(2, argv);
      sz_testrt_stdin_feed("one\ntwo\n");
      sz_testrt_stdout_reset();

      r = sz_io_unsafe_run(sz_sys_args());
      assert(r.ok);
      assert(sz_list_len((SzList *)r.value) == 2);
      assert(strcmp(sz_string_cstr((SzString *)sz_list_head((SzList *)r.value)),
                    "x") == 0);

      r = sz_io_unsafe_run(sz_sys_read_line());
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "one") == 0);
      r = sz_io_unsafe_run(sz_sys_read_line());
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "two") == 0);
      r = sz_io_unsafe_run(sz_sys_read_line());
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "") == 0);

      sz_testrt_stdin_feed("abcdef");
      sz_testrt_stdout_reset();
      r = sz_io_unsafe_run(sz_sys_read(3));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "abc") == 0);
      r = sz_io_unsafe_run(sz_sys_read(3));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "def") == 0);

      {
        size_t base_bytes = 0, base_count = 0;
        size_t live_bytes = 0, live_count = 0;
        sz_testrt_stdin_feed("xy");
        sz_alloc_stats(&base_bytes, &base_count);
        r = sz_io_unsafe_run(sz_sys_read(2));
        assert(r.ok);
        sz_release(r.value);
        sz_alloc_stats(&live_bytes, &live_count);
        assert(live_count == base_count);
        assert(live_bytes == base_bytes);
      }
      r = sz_io_unsafe_run(sz_sys_write(sz_string_from_cstr("raw")));
      assert(r.ok);
      assert(strstr(sz_testrt_stdout_cstr(), "raw") != NULL);

      {
        size_t base_bytes = 0, base_count = 0;
        size_t live_bytes = 0, live_count = 0;
        SzString *s;
        sz_alloc_stats(&base_bytes, &base_count);
        s = sz_string_from_cstr("w");
        r = sz_io_unsafe_run(sz_sys_write(s));
        sz_release(s);
        assert(r.ok);
        sz_alloc_stats(&live_bytes, &live_count);
        assert(live_count == base_count);
        assert(live_bytes == base_bytes);
      }

      r = sz_io_unsafe_run(sz_io_println_cstr("cap"));
      assert(r.ok);
      assert(strstr(sz_testrt_stdout_cstr(), "cap\n") != NULL);

      /* Sealed env: host PATH does not leak; overlay keys resolve. */
      setenv("SCZ_LIVE_ENV_PROBE", "live", 1);
      r = sz_io_unsafe_run(sz_sys_getenv(sz_string_from_cstr("SCZ_LIVE_ENV_PROBE")));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "") == 0);
      r = sz_io_unsafe_run(sz_sys_getenv(sz_string_from_cstr("PATH")));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "") == 0);
      sz_testrt_env_set("SCUZZ_KIT", "sealed");
      r = sz_io_unsafe_run(sz_sys_getenv(sz_string_from_cstr("SCUZZ_KIT")));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "sealed") == 0);
      sz_release(r.value);

      /* Compiler metadata stays inside the simulated environment. */
      {
        SzString *key = sz_string_from_cstr("SCUZZ_EXECUTABLE_SHA256");
        SzIo *read = sz_sys_getenv(key);
        r = sz_io_unsafe_run(read);
        assert(r.ok && strcmp(sz_string_cstr(r.value), "") == 0);
        sz_release(r.value);
        sz_release(read);
        sz_testrt_env_set("SCUZZ_EXECUTABLE_SHA256", "simulated-compiler");
        read = sz_sys_getenv(key);
        sz_release(key);
        r = sz_io_unsafe_run(read);
        assert(r.ok && strcmp(sz_string_cstr(r.value), "simulated-compiler") == 0);
        sz_release(r.value);
        sz_release(read);
      }

      /* Drive.testEnv keys seed the sealed map. Host PATH still does not leak. */
      {
        const char *old_serve = getenv("SCUZZ_SERVE");
        const char *old_kit = getenv("SCUZZ_KIT");
        char serve_save[64];
        char kit_save[64];
        int had_serve = old_serve && old_serve[0];
        int had_kit = old_kit && old_kit[0];
        if (had_serve)
          snprintf(serve_save, sizeof serve_save, "%s", old_serve);
        if (had_kit)
          snprintf(kit_save, sizeof kit_save, "%s", old_kit);
        setenv("SCUZZ_SERVE", "1", 1);
        setenv("SCUZZ_KIT", "sealed", 1);
        sz_testrt_install();
        r = sz_io_unsafe_run(sz_sys_getenv(sz_string_from_cstr("SCUZZ_SERVE")));
        assert(r.ok);
        assert(strcmp(sz_string_cstr((SzString *)r.value), "1") == 0);
        sz_release(r.value);
        r = sz_io_unsafe_run(sz_sys_getenv(sz_string_from_cstr("SCUZZ_KIT")));
        assert(r.ok);
        assert(strcmp(sz_string_cstr((SzString *)r.value), "sealed") == 0);
        sz_release(r.value);
        r = sz_io_unsafe_run(sz_sys_getenv(sz_string_from_cstr("PATH")));
        assert(r.ok);
        assert(strcmp(sz_string_cstr((SzString *)r.value), "") == 0);
        sz_release(r.value);
        unsetenv("SCUZZ_SERVE");
        unsetenv("SCUZZ_KIT");
        sz_testrt_install();
        r = sz_io_unsafe_run(sz_sys_getenv(sz_string_from_cstr("SCUZZ_SERVE")));
        assert(r.ok);
        assert(strcmp(sz_string_cstr((SzString *)r.value), "") == 0);
        sz_release(r.value);
        if (had_serve)
          setenv("SCUZZ_SERVE", serve_save, 1);
        else
          unsetenv("SCUZZ_SERVE");
        if (had_kit)
          setenv("SCUZZ_KIT", kit_save, 1);
        else
          unsetenv("SCUZZ_KIT");
      }

      {
        size_t base_bytes = 0, base_count = 0;
        size_t live_bytes = 0, live_count = 0;
        SzString *key;
        sz_alloc_stats(&base_bytes, &base_count);
        key = sz_string_from_cstr("SCUZZ_KIT");
        r = sz_io_unsafe_run(sz_sys_getenv(key));
        sz_release(key);
        assert(r.ok);
        sz_release(r.value);
        sz_alloc_stats(&live_bytes, &live_count);
        assert(live_count == base_count);
        assert(live_bytes == base_bytes);
      }

      /* Fake pid table: host pid is dead unless registered; kill never SIGTERM. */
      r = sz_io_unsafe_run(sz_sys_alive((int64_t)getpid()));
      assert(r.ok);
      assert(sz_unbox_i64(r.value) == 0);
      sz_testrt_proc_put(4242);
      r = sz_io_unsafe_run(sz_sys_alive(4242));
      assert(r.ok);
      assert(sz_unbox_i64(r.value) == 1);
      r = sz_io_unsafe_run(sz_sys_kill(4242));
      assert(r.ok);
      r = sz_io_unsafe_run(sz_sys_alive(4242));
      assert(r.ok);
      assert(sz_unbox_i64(r.value) == 0);
      r = sz_io_unsafe_run(sz_sys_kill((int64_t)getpid()));
      assert(r.ok);

      {
        size_t base_bytes = 0, base_count = 0;
        size_t live_bytes = 0, live_count = 0;
        sz_alloc_stats(&base_bytes, &base_count);
        sz_testrt_proc_put(7);
        r = sz_io_unsafe_run(sz_sys_alive(7));
        assert(r.ok);
        sz_release(r.value);
        r = sz_io_unsafe_run(sz_sys_kill(7));
        assert(r.ok);
        sz_alloc_stats(&live_bytes, &live_count);
        assert(live_count == base_count);
        assert(live_bytes == base_bytes);
      }
    }

    {
      size_t base_bytes = 0, base_count = 0;
      size_t live_bytes = 0, live_count = 0;
      char *argv[] = {"alpha", "beta"};
      int i;
      /* Pre-install the same fixtures the kit installs (impurity.c: net stub,
       * argv, stdin, note.txt). The kit replaces them with same-size values,
       * so the alloc baseline below stays comparable. Warm the stdout buffer
       * cap for the same reason. */
      sz_testrt_net_stub("http://example.test/v1", "stub-body");
      sz_testrt_sys_set_args(2, argv);
      sz_testrt_stdin_feed("hello-line\n");
      r = sz_io_unsafe_run(sz_fs_write(sz_string_from_cstr("note.txt"),
                                      sz_string_from_cstr("kit-note")));
      assert(r.ok);
      for (i = 0; i < 64; i++)
        sz_testrt_stdout_append("warm-line-for-cap");
      sz_testrt_stdout_reset();
      sz_alloc_stats(&base_bytes, &base_count);
      r = sz_io_unsafe_run(sz_impurity_run_kit());
      assert(r.ok);
      assert(strstr(sz_testrt_stdout_cstr(), "args:") != NULL);
      assert(strstr(sz_testrt_stdout_cstr(), "line:") != NULL);
      assert(strstr(sz_testrt_stdout_cstr(), "impurity-ok\n") != NULL);
      sz_alloc_stats(&live_bytes, &live_count);
      assert(live_count == base_count);
      assert(live_bytes == base_bytes);
    }

    sz_testrt_reset();
    assert(!sz_testrt_clock_is_fake());
    assert(!sz_testrt_fs_is_fake());
    assert(!sz_testrt_sys_is_fake());
    r = sz_io_unsafe_run(sz_impurity_run_kit());
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "TestRuntime") != NULL);
    sz_error_free(r.error);
    r = sz_io_unsafe_run(sz_sys_getenv(sz_string_from_cstr("SCZ_LIVE_ENV_PROBE")));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "live") == 0);
    unsetenv("SCZ_LIVE_ENV_PROBE");
  }

  /* Cooperative fibers: race/both/Queue/Deferred + deterministic TestRuntime. */
  {
    int64_t t0, t1;
    const char *out1;
    const char *out2;
    SzQueue *q;
    SzDeferred *def;

    sz_testrt_install();

    /* race(sleep(100), sleep(1)) wins the short sleep; clock jumps by 1. */
    t0 = sz_testrt_clock_now_ms();
    r = sz_io_unsafe_run(race_drop(
        fm_drop(sz_io_sleep_ms(100), after_sleep_tag, (void *)(intptr_t)100),
        fm_drop(sz_io_sleep_ms(1), after_sleep_tag, (void *)(intptr_t)1)));
    assert(r.ok);
    assert((intptr_t)r.value == 1);
    t1 = sz_testrt_clock_now_ms();
    assert(t1 == t0 + 1);

    /* race(sleep, println) wins println without advancing the sleep. */
    t0 = sz_testrt_clock_now_ms();
    sz_testrt_stdout_reset();
    r = sz_io_unsafe_run(
        race_drop(sz_io_sleep_ms(50), sz_io_println_cstr("race-win")));
    assert(r.ok);
    assert(sz_testrt_clock_now_ms() == t0);
    assert(strstr(sz_testrt_stdout_cstr(), "race-win\n") != NULL);

    /* both println order is stable across runs. */
    sz_testrt_stdout_reset();
    r = sz_io_unsafe_run(
        both_drop(sz_io_println_cstr("a"), sz_io_println_cstr("b")));
    assert(r.ok);
    {
      char saved[64];
      const char *s = sz_testrt_stdout_cstr();
      assert(strlen(s) < sizeof(saved));
      memcpy(saved, s, strlen(s) + 1);
      sz_testrt_stdout_reset();
      r = sz_io_unsafe_run(
          both_drop(sz_io_println_cstr("a"), sz_io_println_cstr("b")));
      assert(r.ok);
      out2 = sz_testrt_stdout_cstr();
      assert(strcmp(saved, out2) == 0);
      assert(strstr(saved, "a\nb\n") != NULL);
      (void)out1;
    }

    /* both(take, offer) parks take until offer wakes it. */
    q = sz_queue_make();
    r = sz_io_unsafe_run(
        both_drop(sz_queue_take(q), sz_queue_offer_cstr(q, "parked")));
    assert(r.ok);
    {
      SzPair *p = (SzPair *)r.value;
      assert(p);
      assert(strcmp(sz_string_cstr((SzString *)p->left), "parked") == 0);
      sz_pair_free(p);
    }
    sz_queue_free(q);

    /* Two parked takes get offers in waiter order (oldest take first). */
    q = sz_queue_make();
    r = sz_io_unsafe_run(both_drop(
        both_drop(sz_queue_take(q), sz_queue_take(q)),
        both_drop(sz_queue_offer_cstr(q, "a"), sz_queue_offer_cstr(q, "b"))));
    assert(r.ok);
    {
      SzPair *outer = (SzPair *)r.value;
      SzPair *takes;
      assert(outer);
      takes = (SzPair *)outer->left;
      assert(takes);
      assert(strcmp(sz_string_cstr((SzString *)takes->left), "a") == 0);
      assert(strcmp(sz_string_cstr((SzString *)takes->right), "b") == 0);
      sz_pair_free(outer);
    }
    sz_queue_free(q);

    /* both(get, complete) parks get until complete wakes it. */
    def = sz_deferred_make();
    r = sz_io_unsafe_run(both_drop(sz_deferred_get(def),
                                    sz_deferred_complete_cstr(def, "go")));
    assert(r.ok);
    {
      SzPair *p = (SzPair *)r.value;
      assert(p);
      assert(strcmp(sz_string_cstr((SzString *)p->left), "go") == 0);
      sz_pair_free(p);
    }
    sz_deferred_free(def);

    /* Two parked gets both wake. Oldest waiter is first in the list. */
    def = sz_deferred_make();
    r = sz_io_unsafe_run(both_drop(
        both_drop(sz_deferred_get(def), sz_deferred_get(def)),
        sz_deferred_complete_cstr(def, "go")));
    assert(r.ok);
    {
      SzPair *outer = (SzPair *)r.value;
      SzPair *gets;
      assert(outer);
      gets = (SzPair *)outer->left;
      assert(gets);
      assert(strcmp(sz_string_cstr((SzString *)gets->left), "go") == 0);
      assert(strcmp(sz_string_cstr((SzString *)gets->right), "go") == 0);
      sz_pair_free(outer);
    }
    sz_deferred_free(def);

    sz_testrt_reset();
  }

  /* PCT (SCUZZ_SCHED_SEED): packed seed is deterministic; FIFO stays a then b. */
  {
    char saved[64];
    const char *s;
    int seed;
    int reversed = 0;
    char seedbuf[16];

    sz_testrt_install();
    unsetenv("SCUZZ_PCT_D");
    unsetenv("SCUZZ_PCT_K");
    setenv("SCUZZ_SCHED_SEED", "0", 1);

    sz_testrt_stdout_reset();
    r = sz_io_unsafe_run(
        both_drop(sz_io_println_cstr("a"), sz_io_println_cstr("b")));
    assert(r.ok);
    s = sz_testrt_stdout_cstr();
    assert(strlen(s) < sizeof(saved));
    memcpy(saved, s, strlen(s) + 1);

    sz_testrt_stdout_reset();
    r = sz_io_unsafe_run(
        both_drop(sz_io_println_cstr("a"), sz_io_println_cstr("b")));
    assert(r.ok);
    assert(strcmp(saved, sz_testrt_stdout_cstr()) == 0);

    unsetenv("SCUZZ_SCHED_SEED");
    sz_testrt_stdout_reset();
    r = sz_io_unsafe_run(
        both_drop(sz_io_println_cstr("a"), sz_io_println_cstr("b")));
    assert(r.ok);
    assert(strstr(sz_testrt_stdout_cstr(), "a\nb\n") != NULL);

    for (seed = 0; seed <= 64; seed++) {
      snprintf(seedbuf, sizeof seedbuf, "%d", seed);
      setenv("SCUZZ_SCHED_SEED", seedbuf, 1);
      sz_testrt_stdout_reset();
      r = sz_io_unsafe_run(
          both_drop(sz_io_println_cstr("a"), sz_io_println_cstr("b")));
      assert(r.ok);
      if (strstr(sz_testrt_stdout_cstr(), "b\na\n") != NULL)
        reversed = 1;
    }
    assert(reversed);

    /* FIFO both(offer L, offer R) then take is L. PCT can take R. Replay. */
    {
      SzQueue *q;
      int right_first = 0;
      int right_seed = -1;

      unsetenv("SCUZZ_SCHED_SEED");
      q = sz_queue_make();
      r = sz_io_unsafe_run(pct_offer_lr_then_take(q));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "L") == 0);
      sz_release(r.value);
      sz_queue_free(q);

      for (seed = 0; seed <= 64; seed++) {
        snprintf(seedbuf, sizeof seedbuf, "%d", seed);
        setenv("SCUZZ_SCHED_SEED", seedbuf, 1);
        q = sz_queue_make();
        r = sz_io_unsafe_run(pct_offer_lr_then_take(q));
        assert(r.ok);
        if (strcmp(sz_string_cstr((SzString *)r.value), "R") == 0) {
          right_first = 1;
          right_seed = seed;
          sz_release(r.value);
          sz_queue_free(q);
          break;
        }
        assert(strcmp(sz_string_cstr((SzString *)r.value), "L") == 0);
        sz_release(r.value);
        sz_queue_free(q);
      }
      assert(right_first);
      snprintf(seedbuf, sizeof seedbuf, "%d", right_seed);
      setenv("SCUZZ_SCHED_SEED", seedbuf, 1);
      q = sz_queue_make();
      r = sz_io_unsafe_run(pct_offer_lr_then_take(q));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "R") == 0);
      sz_release(r.value);
      sz_queue_free(q);
      q = sz_queue_make();
      r = sz_io_unsafe_run(pct_offer_lr_then_take(q));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "R") == 0);
      sz_release(r.value);
      sz_queue_free(q);
    }

    unsetenv("SCUZZ_SCHED_SEED");
    sz_testrt_reset();
  }

  /* Queue.take handoff must survive race / timeout / interrupt cancel. */
  {
    SzQueue *q;
    int seed;
    int race_loser = 0;
    char seedbuf[16];
    char old_seed_buf[32];
    int had_seed = 0;
    const char *old_seed = getenv("SCUZZ_SCHED_SEED");
    if (old_seed) {
      had_seed = 1;
      snprintf(old_seed_buf, sizeof old_seed_buf, "%s", old_seed);
    }

    sz_testrt_install();

    /* Deterministic: cancel the READY take after wake, before it steps. */
    q = sz_queue_make();
    r = sz_io_unsafe_run(fm_drop(fork_drop(sz_queue_take(q)),
                                 cancel_handoff_then_join, q));
    assert(r.ok);
    assert_queue_holds_x_if_take_lost(q, 0);
    sz_queue_free(q);

    for (seed = 0; seed <= 64; seed++) {
      SzPair *p;
      int take_won;
      snprintf(seedbuf, sizeof seedbuf, "%d", seed);
      setenv("SCUZZ_SCHED_SEED", seedbuf, 1);

      /* race winner may be take or println; item must not vanish */
      q = sz_queue_make();
      r = sz_io_unsafe_run(both_drop(
          race_drop(sz_queue_take(q), sz_io_println_cstr("win")),
          sz_queue_offer_cstr(q, "x")));
      assert(r.ok);
      p = (SzPair *)r.value;
      assert(p);
      take_won = value_is_cstr(p->left, "x");
      if (!take_won)
        race_loser = 1;
      sz_pair_free(p);
      assert_queue_holds_x_if_take_lost(q, take_won);
      sz_queue_free(q);

      q = sz_queue_make();
      r = sz_io_unsafe_run(both_drop(
          handle_drop(timeout_drop(seed & 1, sz_queue_take(q)), recover_any_unit,
                      NULL),
          sz_queue_offer_cstr(q, "x")));
      assert(r.ok);
      p = (SzPair *)r.value;
      assert(p);
      take_won = value_is_cstr(p->left, "x");
      sz_pair_free(p);
      assert_queue_holds_x_if_take_lost(q, take_won);
      sz_queue_free(q);

      q = sz_queue_make();
      r = sz_io_unsafe_run(fm_drop(fork_drop(sz_queue_take(q)),
                                   fork_take_offer_interrupt, q));
      assert(r.ok);
      take_won = value_is_cstr(r.value, "x");
      if (r.value)
        sz_release(r.value);
      assert_queue_holds_x_if_take_lost(q, take_won);
      sz_queue_free(q);
    }

    assert(race_loser);
    if (had_seed)
      setenv("SCUZZ_SCHED_SEED", old_seed_buf, 1);
    else
      unsetenv("SCUZZ_SCHED_SEED");
    sz_testrt_reset();
  }

  /* Sys.spawn returns a live pid; Sys.alive reaps after SIGTERM. */
  {
    SzIoResult r;
    int64_t pid;
    int i;
    r = sz_io_unsafe_run(sz_sys_spawn(sz_string_from_cstr("sleep 5")));
    assert(r.ok);
    pid = sz_unbox_i64(r.value);
    assert(pid > 0);
    r = sz_io_unsafe_run(sz_sys_alive(pid));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 1);
    kill((pid_t)pid, SIGTERM);
    r = sz_io_unsafe_run(sz_sys_alive(pid));
    for (i = 0; i < 50 && r.ok && sz_unbox_i64(r.value) == 1; i++) {
      sleep_us(20000);
      r = sz_io_unsafe_run(sz_sys_alive(pid));
    }
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);
  }

  /* Sys.kill sends SIGTERM; Sys.alive then reports the child gone. */
  {
    SzIoResult r;
    int64_t pid;
    int i;
    r = sz_io_unsafe_run(sz_sys_spawn(sz_string_from_cstr("sleep 5")));
    assert(r.ok);
    pid = sz_unbox_i64(r.value);
    assert(pid > 0);
    r = sz_io_unsafe_run(sz_sys_kill(pid));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_sys_alive(pid));
    for (i = 0; i < 50 && r.ok && sz_unbox_i64(r.value) == 1; i++) {
      sleep_us(20000);
      r = sz_io_unsafe_run(sz_sys_alive(pid));
    }
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);
  }

  /* Sys.kill reaps without Sys.alive. Watch kills then spawns. */
  {
    SzIoResult r;
    SzIoResult sr;
    int64_t pid;
    int64_t pid2;
    int i;
    int status = 0;
    int st2 = 0;
    pid_t w;
    r = sz_io_unsafe_run(sz_sys_spawn(sz_string_from_cstr("exec sleep 5")));
    assert(r.ok);
    pid = sz_unbox_i64(r.value);
    sz_release(r.value);
    assert(pid > 0);
    r = sz_io_unsafe_run(sz_sys_kill(pid));
    assert(r.ok);
    for (i = 0; i < 50; i++) {
      if (pid_is_zombie((pid_t)pid))
        break;
      if (kill((pid_t)pid, 0) != 0 && errno == ESRCH)
        break;
      sleep_us(20000);
    }
    sr = sz_io_unsafe_run(sz_sys_spawn(sz_string_from_cstr("true")));
    assert(sr.ok);
    pid2 = sz_unbox_i64(sr.value);
    sz_release(sr.value);
    assert(waitpid((pid_t)pid2, &st2, 0) == (pid_t)pid2);
    assert(!pid_is_zombie((pid_t)pid));
    w = waitpid((pid_t)pid, &status, WNOHANG);
    assert(w == (pid_t)pid || (w < 0 && errno == ECHILD));
    (void)sz_io_unsafe_run(sz_sys_alive(pid2));
    (void)sz_io_unsafe_run(sz_sys_alive(pid));
  }

  /* Cancellation releases unread output after the child exits. */
  {
    int round;
    for (round = 0; round < 24; round++) {
      SzIoResult r;
      int64_t pid;
      int i;
      r = sz_io_unsafe_run(sz_sys_spawn(sz_string_from_cstr(
          "trap 'sleep 0.02; exit 0' TERM; printf 'ready\\nleft\\n'; "
          "while :; do :; done")));
      assert(r.ok);
      pid = sz_unbox_i64(r.value);
      sz_release(r.value);
      r = sz_io_unsafe_run(sz_sys_child_read(pid, 6));
      assert(r.ok);
      assert(strcmp(sz_string_cstr(r.value), "ready\n") == 0);
      sz_release(r.value);
      r = sz_io_unsafe_run(sz_sys_kill(pid));
      assert(r.ok);
      for (i = 0; i < 100; i++) {
        r = sz_io_unsafe_run(sz_sys_alive(pid));
        assert(r.ok);
        if (sz_unbox_i64(r.value) == 0) {
          sz_release(r.value);
          break;
        }
        sz_release(r.value);
        sleep_us(20000);
      }
      assert(i < 100);
    }
  }

  /* Sys.alive probes a non-child pid without a waitpid. */
  {
    SzIoResult r;
    r = sz_io_unsafe_run(sz_sys_alive((int64_t)getpid()));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 1);
    sz_release(r.value);
  }

  /* Out-of-range pids must not truncate into pid_t. 4294967295 casts to
   * -1, which would turn kill(2) into a broadcast to every process we own.
   * alive reports 0; kill is a tolerated no-op; child ops stay unknown. */
  {
    SzIoResult r;
    r = sz_io_unsafe_run(sz_sys_alive(4294967295LL));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);
    sz_release(r.value);
    r = sz_io_unsafe_run(sz_sys_alive(INT64_MAX));
    assert(r.ok);
    assert(sz_unbox_i64(r.value) == 0);
    sz_release(r.value);
    r = sz_io_unsafe_run(sz_sys_kill(4294967295LL));
    assert(r.ok);
    sz_release(r.value);
    r = sz_io_unsafe_run(sz_sys_kill(INT64_MAX));
    assert(r.ok);
    sz_release(r.value);
    r = sz_io_unsafe_run(sz_sys_child_read(4294967295LL, 1));
    assert(!r.ok);
    sz_error_free(r.error);
    r = sz_io_unsafe_run(sz_sys_child_close(4294967295LL));
    assert(r.ok);
    sz_release(r.value);
  }

  /* Sys.childRead fails when child output exceeds the 1 MiB cap. */
  {
    SzIoResult r;
    int64_t pid;
    int i;
    r = sz_io_unsafe_run(
        sz_sys_spawn(sz_string_from_cstr("head -c 2000000 /dev/zero")));
    assert(r.ok);
    pid = sz_unbox_i64(r.value);
    sz_release(r.value);
    assert(pid > 0);
    /* Read zero bytes so the buffer fills to the cap. */
    for (i = 0; i < 4000; i++) {
      r = sz_io_unsafe_run(sz_sys_child_read(pid, 0));
      if (!r.ok)
        break;
      sz_release(r.value);
      sleep_us(1000);
    }
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "exceeds 1 MiB"));
    sz_error_free(r.error);
    (void)sz_io_unsafe_run(sz_sys_kill(pid));
  }

  /* Sys.spawn pipes: write stdin, read stdout (dd copies five bytes). */
  {
    SzIoResult pr;
    int64_t pid;
    SzString *cmd;
    SzString *msg;
    SzString *got;
    cmd = sz_string_from_cstr("dd bs=1 count=5 2>/dev/null");
    pr = sz_io_unsafe_run(sz_sys_spawn(cmd));
    sz_release(cmd);
    assert(pr.ok);
    pid = sz_unbox_i64(pr.value);
    sz_release(pr.value);
    assert(pid > 0);
    msg = sz_string_from_cstr("hello");
    pr = sz_io_unsafe_run(sz_sys_child_write(pid, msg));
    sz_release(msg);
    assert(pr.ok);
    pr = sz_io_unsafe_run(sz_sys_child_read(pid, 5));
    assert(pr.ok);
    got = (SzString *)pr.value;
    assert(got && got->len == 5);
    assert(memcmp(sz_string_cstr(got), "hello", 5) == 0);
    sz_release(got);
    pr = sz_io_unsafe_run(sz_sys_child_close(pid));
    assert(pr.ok);
    pr = sz_io_unsafe_run(sz_sys_kill(pid));
    assert(pr.ok);
  }

  /* Close child stdin so cat flushes and later reads are EOF. */
  {
    SzIoResult pr;
    int64_t pid;
    SzString *cmd;
    SzString *msg;
    SzString *got;
    cmd = sz_string_from_cstr("cat");
    pr = sz_io_unsafe_run(sz_sys_spawn(cmd));
    sz_release(cmd);
    assert(pr.ok);
    pid = sz_unbox_i64(pr.value);
    sz_release(pr.value);
    msg = sz_string_from_cstr("xy");
    pr = sz_io_unsafe_run(sz_sys_child_write(pid, msg));
    sz_release(msg);
    assert(pr.ok);
    pr = sz_io_unsafe_run(sz_sys_child_close(pid));
    assert(pr.ok);
    pr = sz_io_unsafe_run(sz_sys_child_read(pid, 3));
    assert(pr.ok);
    got = (SzString *)pr.value;
    assert(got && got->len == 2);
    assert(memcmp(sz_string_cstr(got), "xy", 2) == 0);
    sz_release(got);
    pr = sz_io_unsafe_run(sz_sys_kill(pid));
    assert(pr.ok);
  }

  /* Sys.childRead on an unknown pid fails like Sys.childWrite. */
  {
    SzIoResult pr;
    pr = sz_io_unsafe_run(sz_sys_child_read(999999, 1));
    assert(!pr.ok);
    assert(pr.error &&
           strstr(sz_string_cstr(pr.error->message), "unknown pid") != NULL);
    sz_error_free(pr.error);
  }

  /* Child read parks; a peer fiber writes before the copy finishes. */
  {
    SzIoResult pr;
    SzPair *pair;
    SzString *cmd;
    SzString *got;
    cmd = sz_string_from_cstr("dd bs=1 count=5 2>/dev/null");
    pr = sz_io_unsafe_run(sz_sys_spawn(cmd));
    sz_release(cmd);
    assert(pr.ok);
    g_pipe_pid = sz_unbox_i64(pr.value);
    sz_release(pr.value);
    pr = sz_io_unsafe_run(both_drop(
        sz_sys_child_read(g_pipe_pid, 5),
        fm_drop(sz_io_sleep_ms(30), pipe_write_hello, NULL)));
    assert(pr.ok);
    pair = (SzPair *)pr.value;
    assert(pair && pair->left);
    got = (SzString *)pair->left;
    assert(got && got->len == 5);
    assert(memcmp(sz_string_cstr(got), "hello", 5) == 0);
    sz_release(pair);
    pr = sz_io_unsafe_run(sz_sys_child_close(g_pipe_pid));
    assert(pr.ok);
    pr = sz_io_unsafe_run(sz_sys_kill(g_pipe_pid));
    assert(pr.ok);
    g_pipe_pid = 0;
  }
  {
    r = sz_io_unsafe_run(sz_sys_exec(sz_string_from_cstr("true")));
    assert(r.ok);
    {
      SzPair *tup = (SzPair *)r.value;
      SzPair *io = (SzPair *)tup->right;
      assert(sz_unbox_i64(tup->left) == 0);
      assert(sz_string_len((SzString *)io->left) == 0);
      assert(sz_string_len((SzString *)io->right) == 0);
    }
    sz_release(r.value);
    r = sz_io_unsafe_run(sz_sys_exec(sz_string_from_cstr("exit 7")));
    assert(r.ok);
    {
      SzPair *tup = (SzPair *)r.value;
      assert(sz_unbox_i64(tup->left) == 7);
    }
    sz_release(r.value);
    r = sz_io_unsafe_run(
        sz_sys_exec(sz_string_from_cstr("echo out; echo err >&2; exit 3")));
    assert(r.ok);
    {
      SzPair *tup = (SzPair *)r.value;
      SzPair *io = (SzPair *)tup->right;
      assert(sz_unbox_i64(tup->left) == 3);
      assert(strcmp(sz_string_cstr((SzString *)io->left), "out\n") == 0);
      assert(strcmp(sz_string_cstr((SzString *)io->right), "err\n") == 0);
    }
    sz_release(r.value);
  }

  {
    /* Each shell owns its cancellation group under repeated starts. */
    SzString *cmd = sz_string_from_cstr("test \"$(ps -o pgid= -p $$)\" -eq $$");
    for (int i = 0; i < 32; i++) {
      r = sz_io_unsafe_run(sz_sys_exec(cmd));
      assert(r.ok);
      SzPair *result = (SzPair *)r.value;
      SzPair *output = (SzPair *)result->right;
      assert(sz_unbox_i64(result->left) == 0);
      assert(sz_string_len((SzString *)output->right) == 0);
      sz_release(r.value);
    }
    sz_release(cmd);
  }

  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *cmd = sz_string_from_cstr("true");
      r = sz_io_unsafe_run(sz_sys_exec(cmd));
      sz_release(cmd);
      assert(r.ok);
      sz_release(r.value);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    int status = 0;
    (void)sz_io_unsafe_run(sz_sys_alive(0));
    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *cmd = sz_string_from_cstr("true");
      int64_t pid;
      r = sz_io_unsafe_run(sz_sys_spawn(cmd));
      sz_release(cmd);
      assert(r.ok);
      pid = sz_unbox_i64(r.value);
      sz_release(r.value);
      assert(waitpid((pid_t)pid, &status, 0) == (pid_t)pid);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* TestRuntime rejects Sys.exec / Sys.spawn so sim cannot fork a child. */
  {
    SzIoResult tr;
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    sz_testrt_install();
    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *cmd = sz_string_from_cstr("true");
      tr = sz_io_unsafe_run(sz_sys_exec(cmd));
      sz_release(cmd);
      assert(!tr.ok);
      assert(tr.error &&
             strstr(sz_string_cstr(tr.error->message), "TestRuntime") != NULL);
      sz_error_free(tr.error);
      cmd = sz_string_from_cstr("true");
      tr = sz_io_unsafe_run(sz_sys_spawn(cmd));
      sz_release(cmd);
      assert(!tr.ok);
      assert(tr.error &&
             strstr(sz_string_cstr(tr.error->message), "TestRuntime") != NULL);
      sz_error_free(tr.error);
      {
        SzString *msg = sz_string_from_cstr("x");
        tr = sz_io_unsafe_run(sz_sys_child_write(1, msg));
        sz_release(msg);
        assert(!tr.ok);
        assert(tr.error &&
               strstr(sz_string_cstr(tr.error->message), "TestRuntime") != NULL);
        sz_error_free(tr.error);
        tr = sz_io_unsafe_run(sz_sys_child_read(1, 1));
        assert(!tr.ok);
        assert(tr.error &&
               strstr(sz_string_cstr(tr.error->message), "TestRuntime") != NULL);
        sz_error_free(tr.error);
        tr = sz_io_unsafe_run(sz_sys_child_close(1));
        assert(!tr.ok);
        assert(tr.error &&
               strstr(sz_string_cstr(tr.error->message), "TestRuntime") != NULL);
        sz_error_free(tr.error);
      }
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
    sz_testrt_reset();
  }

  /* Sys.exec / Sys.spawn built before TestRuntime still reject at run. */
  {
    SzIoResult tr;
    SzString *cmd = sz_string_from_cstr("true");
    SzIo *exec_io = sz_sys_exec(cmd);
    SzIo *spawn_io = sz_sys_spawn(cmd);
    sz_release(cmd);
    sz_testrt_install();
    tr = sz_io_unsafe_run(exec_io);
    assert(!tr.ok);
    assert(tr.error &&
           strstr(sz_string_cstr(tr.error->message), "TestRuntime") != NULL);
    sz_error_free(tr.error);
    tr = sz_io_unsafe_run(spawn_io);
    assert(!tr.ok);
    assert(tr.error &&
           strstr(sz_string_cstr(tr.error->message), "TestRuntime") != NULL);
    sz_error_free(tr.error);
    sz_testrt_reset();
  }

  /* Sys.exec parks; a peer fiber runs before the child exits. */
  {
    SzPair *pair;
    g_peer_flag = 0;
    r = sz_io_unsafe_run(both_drop(
        fm_drop(sz_sys_exec(sz_string_from_cstr("sleep 0.08")),
                      exec_then_flag, NULL),
        fm_drop(sz_io_println_cstr("peer"), assert_peer_quiet, NULL)));
    assert(r.ok);
    pair = (SzPair *)r.value;
    assert(pair && pair->left);
    {
      SzPair *got = (SzPair *)pair->left;
      assert(sz_unbox_i64(got->left) == 0);
    }
    assert(g_peer_flag == 1);
  }

  /* A zero-delay loop cannot bypass the simulation step limit. */
  {
    char path[] = "/tmp/scuzz-step-limit-XXXXXX";
    char message[8192];
    int fd = mkstemp(path);
    int status;
    pid_t child;
    ssize_t n;
    assert(fd >= 0);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
      alarm(10);
      assert(dup2(fd, STDERR_FILENO) >= 0);
      close(fd);
      sz_testrt_install();
      SzIo *sleep = sz_io_sleep_ms(0);
      SzIo *loop = sz_io_forever(sleep);
      SzIo *timed = sz_io_timeout(1, loop);
      sz_release(sleep);
      sz_release(loop);
      sz_io_unsafe_run(timed);
      _exit(1);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(lseek(fd, 0, SEEK_SET) == 0);
    n = read(fd, message, sizeof message - 1);
    assert(n >= 0);
    message[n] = 0;
    close(fd);
    unlink(path);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    assert(strstr(message, "simulation exceeds 1000000 scheduler steps"));
  }

  /* Cancel kills a shell child, including after the shell exits. */
  {
    int shell_exits;
    for (shell_exits = 0; shell_exits <= 1; shell_exits++) {
      char path[] = "/tmp/scuzz-exec-child-XXXXXX";
      char command[256];
      int fd = mkstemp(path);
      int child = 0;
      int stopped = 0;
      int i;
      FILE *file;
      assert(fd >= 0);
      close(fd);
      snprintf(command, sizeof command,
               "sleep 30 & echo $! > %s; %s", path,
               shell_exits ? "exit 0" : "wait");
      SzString *cmd = sz_string_from_cstr(command);
      SzIo *exec = sz_sys_exec(cmd);
      SzIo *timed = sz_io_timeout(200, exec);
      sz_release(cmd);
      sz_release(exec);
      r = sz_io_unsafe_run(timed);
      assert(!r.ok);
      sz_error_free(r.error);
      file = fopen(path, "r");
      assert(file && fscanf(file, "%d", &child) == 1 && child > 0);
      fclose(file);
      unlink(path);
      for (i = 0; i < 100; i++) {
        if (kill((pid_t)child, 0) < 0 || pid_is_zombie((pid_t)child)) {
          stopped = 1;
          break;
        }
        usleep(10000);
      }
      if (!stopped)
        kill((pid_t)child, SIGKILL);
      assert(stopped);
    }
  }

  /* Cancel of a long child reaps it. */
  {
    SzString *cmd = sz_string_from_cstr("exec sleep 30");
    r = sz_io_unsafe_run(race_drop(
        sz_sys_exec (cmd),
        sz_io_sleep_ms(1000)));
    sz_release(cmd);
    assert(r.ok);
    if (r.value)
      sz_release(r.value);
#ifdef __linux__
    {
      int leftover = kill_reap_sleep_children();
      assert(leftover == 0);
    }
#endif
  }

  /* Capture over 1 MiB fails. */
  {
    SzString *cmd = sz_string_from_cstr("dd if=/dev/zero bs=1024 count=2048 2>/dev/null");
    r = sz_io_unsafe_run(sz_sys_exec (cmd));
    sz_release(cmd);
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "1 MiB") != NULL);
    sz_error_free(r.error);
  }

  /* Live Net.serveOnce: client thread GET while this fiber accepts. */
  {
    pthread_t th;
    int port = 18473;
    void *ret = NULL;
    pthread_create(&th, NULL, live_get_client, &port);
    r = sz_io_unsafe_run(sz_net_serve_once(port, serve_path_ok, NULL));
    pthread_join(th, &ret);
    assert(r.ok);
    assert(ret && strstr((char *)ret, "ok:/x") != NULL);
  }

  /* Live POST: handler reads the request body. */
  {
    SzString *url = sz_string_from_cstr("http://127.0.0.1:18483/echo");
    SzString *body = sz_string_from_cstr("hi");
    SzPair *pair;
    r = sz_io_unsafe_run(both_drop(sz_net_serve_once(18483, serve_echo_req, NULL),
                                  sz_net_http_post(url, NULL, body)));
    sz_release(url);
    sz_release(body);
    assert(r.ok);
    pair = (SzPair *)r.value;
    assert(pair && pair->right);
    assert(strcmp(http_resp_body_cstr(pair->right), "POST:/echo:hi") == 0);
    assert(http_resp_status(pair->right) == 200);
    sz_pair_free(pair);
  }

  /* Live HTTPS against a plain HTTP server fails the handshake. */
  {
    SzString *url = sz_string_from_cstr("https://127.0.0.1:18484/x");
    r = sz_io_unsafe_run(both_drop(sz_net_serve_once(18484, serve_path_ok, NULL),
                                  sz_net_http_get(url, NULL)));
    sz_release(url);
    assert(!r.ok);
    assert(r.error);
    assert(!strstr(sz_string_cstr(r.error->message), "only http"));
    sz_error_free(r.error);
  }

  /* Live HTTPS against serveOnceTls completes the handshake. */
  {
    SzString *url = sz_string_from_cstr("https://127.0.0.1:18485/x");
    SzPair *pair;
    r = sz_io_unsafe_run(both_drop(sz_net_serve_once_tls(18485, serve_path_ok, NULL),
                                  sz_net_http_get(url, NULL)));
    sz_release(url);
    assert(r.ok);
    pair = (SzPair *)r.value;
    assert(pair && pair->right);
    assert(strcmp(http_resp_body_cstr(pair->right), "ok:/x") == 0);
    assert(http_resp_status(pair->right) == 200);
    sz_pair_free(pair);
  }

  /* URLSession rules reject the untrusted loopback process cert. */
  {
    SzString *url = sz_string_from_cstr("https://127.0.0.1:18486/x");
    setenv("SCUZZ_NET_SESSION", "1", 1);
    r = sz_io_unsafe_run(both_drop(sz_net_serve_once_tls(18486, serve_path_ok, NULL),
                                  sz_net_http_get(url, NULL)));
    unsetenv("SCUZZ_NET_SESSION");
    sz_release(url);
    assert(!r.ok);
    assert(r.error);
    assert(strstr(sz_string_cstr(r.error->message), "certificate rejected") != NULL);
    sz_error_free(r.error);
  }

  /* A session client reports a peer that closes during handshake as TLS failed. */
  {
    pthread_t th;
    int port = 18487;
    void *ret = NULL;
    SzString *url = sz_string_from_cstr("https://127.0.0.1:18487/x");
    pthread_create(&th, NULL, listen_close, &port);
    sleep_us(20000);
    setenv("SCUZZ_NET_SESSION", "1", 1);
    r = sz_io_unsafe_run(sz_net_http_get(url, NULL));
    unsetenv("SCUZZ_NET_SESSION");
    pthread_join(th, &ret);
    sz_release(url);
    assert(ret == (void *)1);
    assert(!r.ok);
    assert(r.error);
    assert(strstr(sz_string_cstr(r.error->message), "TLS failed") != NULL);
    assert(strstr(sz_string_cstr(r.error->message), "certificate rejected") == NULL);
    sz_error_free(r.error);
  }

  /* Live HTTPS serve with the app cert and key files. A client that trusts
   * that cert completes. A client that trusts a different cert does not. */
  {
    char cert[] = "/tmp/scuzz-app-cert.pem";
    char key[] = "/tmp/scuzz-app-key.pem";
    char other[] = "/tmp/scuzz-app-other.pem";
    char other_key[] = "/tmp/scuzz-app-other-key.pem";
    char bad_key[] = "/tmp/scuzz-app-bad-key.pem";
    int port = 18492;
    struct TlsFileCheck ck;
    pthread_t th;
    SzString *cert_s;
    SzString *key_s;
    assert(write_app_cert(cert, key, "localhost"));
    assert(write_app_cert(other, other_key, "localhost"));
    assert(write_app_cert("/tmp/scuzz-app-mismatch-cert.pem", bad_key, "localhost"));
    cert_s = sz_string_from_cstr(cert);
    key_s = sz_string_from_cstr(key);
    ck.port = port;
    ck.ca = cert;
    pthread_create(&th, NULL, tls_file_client, &ck);
    r = sz_io_unsafe_run(sz_net_serve_once_tls_files(port, cert_s, key_s, serve_path_ok, NULL));
    pthread_join(th, NULL);
    sz_release(cert_s);
    sz_release(key_s);
    assert(r.ok);
    assert(ck.ok);
    assert(strcmp(ck.body, "ok:/x") == 0);

    /* The other cert is not the one the server presents. */
    ck.port = 18493;
    ck.ca = other;
    ck.ok = 0;
    cert_s = sz_string_from_cstr(cert);
    key_s = sz_string_from_cstr(key);
    pthread_create(&th, NULL, tls_file_client, &ck);
    r = sz_io_unsafe_run(sz_net_serve_once_tls_files(18493, cert_s, key_s, serve_path_ok, NULL));
    pthread_join(th, NULL);
    sz_release(cert_s);
    sz_release(key_s);
    assert(!ck.ok);
    if (!r.ok)
      sz_error_free(r.error);

    /* A missing cert file fails before listen. */
    cert_s = sz_string_from_cstr("/tmp/scuzz-app-missing.pem");
    key_s = sz_string_from_cstr(key);
    r = sz_io_unsafe_run(sz_net_serve_once_tls_files(18494, cert_s, key_s, serve_path_ok, NULL));
    sz_release(cert_s);
    sz_release(key_s);
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "TLS cert"));
    sz_error_free(r.error);

    /* A key that does not match the cert fails. */
    cert_s = sz_string_from_cstr("/tmp/scuzz-app-mismatch-cert.pem");
    key_s = sz_string_from_cstr(key);
    r = sz_io_unsafe_run(sz_net_serve_tls_files(18495, cert_s, key_s, serve_path_ok, NULL));
    sz_release(cert_s);
    sz_release(key_s);
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "TLS cert"));
    sz_error_free(r.error);

    /* An empty path fails. */
    cert_s = sz_string_from_cstr("");
    key_s = sz_string_from_cstr(key);
    r = sz_io_unsafe_run(sz_net_serve_once_tls_files(18496, cert_s, key_s, serve_path_ok, NULL));
    sz_release(cert_s);
    sz_release(key_s);
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "TLS cert"));
    sz_error_free(r.error);

    unlink(cert);
    unlink(key);
    unlink(other);
    unlink(other_key);
    unlink(bad_key);
    unlink("/tmp/scuzz-app-mismatch-cert.pem");
  }

  /* Live TCP echo and a 10000-byte read (drain until n, not a 4096 cap). */
  {
    SzNetSock *ln;
    SzNetSock *a;
    SzNetSock *b;
    SzPair *pair;
    SzString *host = sz_string_from_cstr("127.0.0.1");
    SzString *hi = sz_string_from_cstr("hello");
    r = sz_io_unsafe_run(sz_net_tcp_listen(19111));
    assert(r.ok);
    ln = (SzNetSock *)r.value;
    r = sz_io_unsafe_run(both_drop(sz_net_tcp_accept(ln),
                                  sz_net_tcp_connect(host, 19111)));
    sz_release(host);
    assert(r.ok);
    pair = (SzPair *)r.value;
    a = (SzNetSock *)pair->left;
    b = (SzNetSock *)pair->right;
    sz_retain(a);
    sz_retain(b);
    sz_pair_free(pair);
    r = sz_io_unsafe_run(sz_net_tcp_write(b, hi));
    sz_release(hi);
    assert(r.ok);
    r = sz_io_unsafe_run(sz_net_tcp_read(a, 16));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "hello") == 0);
    sz_release(r.value);
    {
      char *blob = (char *)malloc(10000);
      SzString *big;
      assert(blob);
      memset(blob, 'z', 10000);
      big = sz_string_from_bytes(blob, 10000);
      free(blob);
      r = sz_io_unsafe_run(sz_net_tcp_write(b, big));
      sz_release(big);
      assert(r.ok);
      r = sz_io_unsafe_run(sz_net_tcp_read(a, 10000));
      assert(r.ok);
      assert(sz_string_len((SzString *)r.value) == 10000);
      sz_release(r.value);
    }
    r = sz_io_unsafe_run(sz_net_tcp_close(a));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_net_tcp_close(b));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_net_tcp_close(ln));
    assert(r.ok);
    sz_release(a);
    sz_release(b);
    sz_release(ln);
  }

  /* Live UDP ping on IPv4 localhost. */
  {
    SzNetSock *a;
    SzNetSock *b;
    SzPair *pair;
    SzString *host = sz_string_from_cstr("127.0.0.1");
    SzString *msg = sz_string_from_cstr("ping");
    r = sz_io_unsafe_run(sz_net_udp_bind(19112));
    assert(r.ok);
    a = (SzNetSock *)r.value;
    r = sz_io_unsafe_run(sz_net_udp_bind(19113));
    assert(r.ok);
    b = (SzNetSock *)r.value;
    r = sz_io_unsafe_run(sz_net_udp_send(a, host, 19113, msg));
    sz_release(host);
    sz_release(msg);
    assert(r.ok);
    r = sz_io_unsafe_run(sz_net_udp_recv(b, 32));
    assert(r.ok);
    pair = (SzPair *)r.value;
    assert(strcmp(sz_string_cstr((SzString *)((SzPair *)pair->right)->right),
                  "ping") == 0);
    sz_pair_free(pair);
    r = sz_io_unsafe_run(sz_net_udp_close(a));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_net_udp_close(b));
    assert(r.ok);
    sz_release(a);
    sz_release(b);
  }

  /* Client connects and never sends GET: serve fails in ~1s instead of hanging. */
  {
    pthread_t th;
    int port = 18585;
    int64_t t0;
    int64_t t1;
    pthread_create(&th, NULL, connect_hold, &port);
    t0 = sz_clock_monotonic_ms_sync();
    r = sz_io_unsafe_run(sz_net_serve_once(port, serve_path_ok, NULL));
    t1 = sz_clock_monotonic_ms_sync();
    pthread_join(th, NULL);
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "request timed out"));
    sz_error_free(r.error);
    assert(t1 - t0 >= 900);
    assert(t1 - t0 < 2500);
  }

  /* Persistent serve: a timed-out idle client does not block the next GET. */
  {
    pthread_t th_idle;
    pthread_t th_get;
    int port = 18587;
    void *ret = NULL;
    pthread_create(&th_idle, NULL, connect_hold, &port);
    pthread_create(&th_get, NULL, delayed_live_get, &port);
    r = sz_io_unsafe_run(race_drop(sz_net_serve(port, serve_path_ok, NULL),
                                   sz_io_sleep_ms(2500)));
    pthread_join(th_idle, NULL);
    pthread_join(th_get, &ret);
    assert(r.ok);
    assert(ret && strstr((char *)ret, "ok:/x") != NULL);
  }

  /* Client connects and closes without a GET: serveOnce fails. */
  {
    pthread_t th;
    int port = 18589;
    pthread_create(&th, NULL, connect_close, &port);
    r = sz_io_unsafe_run(sz_net_serve_once(port, serve_path_ok, NULL));
    pthread_join(th, NULL);
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "expected HTTP request"));
    sz_error_free(r.error);
  }

  /* Persistent serve: a closed-without-GET client does not block the next GET. */
  {
    pthread_t th_bad;
    pthread_t th_get;
    int port = 18588;
    void *ret = NULL;
    pthread_create(&th_bad, NULL, connect_close, &port);
    pthread_create(&th_get, NULL, soon_live_get, &port);
    r = sz_io_unsafe_run(race_drop(sz_net_serve(port, serve_path_ok, NULL),
                                   sz_io_sleep_ms(400)));
    pthread_join(th_bad, NULL);
    pthread_join(th_get, &ret);
    assert(r.ok);
    assert(ret && strstr((char *)ret, "ok:/x") != NULL);
  }

  /* Client GET then never reads: serve fails in ~1s instead of hanging on write. */
  {
    pthread_t th;
    int port = 18586;
    int64_t t0;
    int64_t t1;
    pthread_create(&th, NULL, get_then_hold, &port);
    t0 = sz_clock_monotonic_ms_sync();
    r = sz_io_unsafe_run(sz_net_serve_once(port, serve_big_ok, NULL));
    t1 = sz_clock_monotonic_ms_sync();
    pthread_join(th, NULL);
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "write timed out"));
    sz_error_free(r.error);
    assert(t1 - t0 >= 900);
    assert(t1 - t0 < 2500);
  }

  /* Client GET then RST: serveOnce fails with write failed. */
  {
    pthread_t th;
    int port = 18590;
    pthread_create(&th, NULL, get_then_rst, &port);
    r = sz_io_unsafe_run(sz_net_serve_once(port, serve_padded_ok, NULL));
    pthread_join(th, NULL);
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "write failed"));
    sz_error_free(r.error);
  }

  /* Persistent serve: a reset-during-write client does not block the next GET. */
  {
    pthread_t th_bad;
    pthread_t th_get;
    int port = 18591;
    void *ret = NULL;
    pthread_create(&th_bad, NULL, get_then_rst, &port);
    pthread_create(&th_get, NULL, soon_live_get, &port);
    r = sz_io_unsafe_run(race_drop(sz_net_serve(port, serve_padded_ok, NULL),
                                   sz_io_sleep_ms(400)));
    pthread_join(th_bad, NULL);
    pthread_join(th_get, &ret);
    assert(r.ok);
    assert(ret && strstr((char *)ret, "ok:/x") != NULL);
  }

  /* Handler fail: serveOnce fails. */
  {
    pthread_t th;
    int port = 18592;
    g_serve_fail_n = 0;
    pthread_create(&th, NULL, live_get_client, &port);
    r = sz_io_unsafe_run(sz_net_serve_once(port, serve_fail_then_ok, NULL));
    pthread_join(th, NULL);
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "handler boom"));
    sz_error_free(r.error);
  }

  /* Persistent serve: a failing handler does not block the next GET. */
  {
    pthread_t th;
    int port = 18593;
    void *ret = NULL;
    g_serve_fail_n = 0;
    pthread_create(&th, NULL, two_live_gets, &port);
    r = sz_io_unsafe_run(race_drop(sz_net_serve(port, serve_fail_then_ok, NULL),
                                   sz_io_sleep_ms(400)));
    pthread_join(th, &ret);
    assert(r.ok);
    assert(ret && strstr((char *)ret, "ok:/x") != NULL);
  }

  /* poll parks so a peer fiber can run before the fd is readable. */
  {
    pthread_t th;
    int fds[2];
    char c = 0;
    assert(pipe(fds) == 0);
    g_peer_flag = 0;
    pthread_create(&th, NULL, pipe_late_write, &fds[1]);
    r = sz_io_unsafe_run(both_drop(
        sz_io_poll_readable(fds[0]),
        fm_drop(sz_io_println_cstr("peer"), assert_peer_quiet, NULL)));
    pthread_join(th, NULL);
    assert(r.ok);
    assert(read(fds[0], &c, 1) == 1 && c == 'x');
    close(fds[0]);
    close(fds[1]);
  }

  /* Live accept parks; a peer fiber runs before the client dials. */
  {
    pthread_t th;
    int port = 18475;
    void *ret = NULL;
    g_peer_flag = 0;
    pthread_create(&th, NULL, live_get_client_late, &port);
    r = sz_io_unsafe_run(both_drop(
        sz_net_serve_once(port, serve_path_ok, NULL),
        fm_drop(sz_io_println_cstr("peer"), assert_peer_quiet, NULL)));
    pthread_join(th, &ret);
    assert(r.ok);
    assert(ret && strstr((char *)ret, "ok:/x") != NULL);
  }

  /* Live httpGet parks on connect/read; serve peer answers without a client thread. */
  {
    int port = 18576;
    char url[64];
    SzPair *pair;
    snprintf(url, sizeof url, "http://127.0.0.1:%d/x", port);
    r = sz_io_unsafe_run(both_drop(
        sz_net_serve_once(port, serve_path_ok, NULL),
        fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                      sz_string_from_cstr(url))));
    assert(r.ok);
    pair = (SzPair *)r.value;
    assert(pair && pair->right);
    assert(strcmp(http_resp_body_cstr(pair->right), "ok:/x") == 0);
    assert(http_resp_status(pair->right) == 200);
  }

  /* Live Net.serveOnce on ::1: httpGet through IPv6 literal. */
  {
    int port = 18581;
    char url[64];
    SzPair *pair;
    snprintf(url, sizeof url, "http://[::1]:%d/x", port);
    r = sz_io_unsafe_run(both_drop(
        sz_net_serve_once(port, serve_path_ok, NULL),
        fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                      sz_string_from_cstr(url))));
    assert(r.ok);
    pair = (SzPair *)r.value;
    assert(pair && pair->right);
    assert(strcmp(http_resp_body_cstr(pair->right), "ok:/x") == 0);
    assert(http_resp_status(pair->right) == 200);
  }

  /* Live httpGet Host includes a non-default port (RFC 9110). */
  {
    pthread_t th;
    int port = 18620;
    char url[64];
    char want[64];
    snprintf(url, sizeof url, "http://127.0.0.1:%d/x", port);
    snprintf(want, sizeof want, "Host: 127.0.0.1:%d", port);
    pthread_create(&th, NULL, capture_http_req4, &port);
    r = sz_io_unsafe_run(fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                                      sz_string_from_cstr(url)));
    pthread_join(th, NULL);
    assert(r.ok);
    sz_release(r.value);
    assert(strstr(g_http_captured, want) != NULL);
    assert(strstr(g_http_captured, "Host: 127.0.0.1\r\n") == NULL);
  }

  /* Live httpGet Host for IPv6 includes the non-default port in brackets. */
  {
    pthread_t th;
    int port = 18621;
    char url[64];
    char want[64];
    snprintf(url, sizeof url, "http://[::1]:%d/x", port);
    snprintf(want, sizeof want, "Host: [::1]:%d", port);
    pthread_create(&th, NULL, capture_http_req6, &port);
    r = sz_io_unsafe_run(fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                                      sz_string_from_cstr(url)));
    pthread_join(th, NULL);
    assert(r.ok);
    sz_release(r.value);
    assert(strstr(g_http_captured, want) != NULL);
  }

  /* Port 80 Host is host-only. Bind 80 is not required. */
  {
    char host[64];
    sz_net_test_http_host_header("127.0.0.1", 80, host, sizeof host);
    assert(strcmp(host, "127.0.0.1") == 0);
    sz_net_test_http_host_header("127.0.0.1", 18620, host, sizeof host);
    assert(strcmp(host, "127.0.0.1:18620") == 0);
    sz_net_test_http_host_header("::1", 80, host, sizeof host);
    assert(strcmp(host, "[::1]") == 0);
    sz_net_test_http_host_header("::1", 18621, host, sizeof host);
    assert(strcmp(host, "[::1]:18621") == 0);
    assert(sz_net_test_serve_v4_is_any() == 1);
  }

  /* HTTP status and headers: 404 plus X-Trace. */
  {
    SzString *url = sz_string_from_cstr("http://127.0.0.1:18490/nope");
    SzPair *pair;
    r = sz_io_unsafe_run(both_drop(sz_net_serve_once(18490, serve_not_found, NULL),
                                  sz_net_http_get(url, NULL)));
    sz_release(url);
    assert(r.ok);
    pair = (SzPair *)r.value;
    assert(pair && pair->right);
    assert(http_resp_status(pair->right) == 404);
    assert(strcmp(http_resp_body_cstr(pair->right), "missing") == 0);
    assert(strcmp(http_resp_hdr(pair->right, "X-Trace"), "miss") == 0);
    sz_pair_free(pair);
  }

  /* Live Net.serve: a wide port that truncates to 18622 must not bind 18622. */
  {
    int port = 18622;
    r = sz_io_unsafe_run(
        sz_net_serve((int64_t)((1ULL << 32) | (unsigned)port), serve_path_ok,
                     NULL));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "port must be 1..65535") !=
               NULL);
    sz_error_free(r.error);
    assert(try_bind_v4(port) == 0);
    r = sz_io_unsafe_run(sz_net_serve(-4294967216LL, serve_path_ok, NULL));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "port must be 1..65535") !=
               NULL);
    sz_error_free(r.error);
  }

  /* v4 listen occupied: persistent serve stays on ::1 for two GETs. */
  {
    int port = 18603;
    int v4hold = -1;
    int v6probe = -1;
    int one = 1;
    struct sockaddr_in a4;
    struct sockaddr_in6 a6;
    pthread_t th;
    void *ret = NULL;
    v6probe = socket(AF_INET6, SOCK_STREAM, 0);
    if (v6probe >= 0) {
      setsockopt(v6probe, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef IPV6_V6ONLY
      setsockopt(v6probe, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one);
#endif
      memset(&a6, 0, sizeof a6);
      a6.sin6_family = AF_INET6;
      a6.sin6_port = htons((uint16_t)port);
      if (inet_pton(AF_INET6, "::1", &a6.sin6_addr) == 1 &&
          bind(v6probe, (struct sockaddr *)&a6, sizeof a6) == 0)
        listen(v6probe, 1);
      else {
        close(v6probe);
        v6probe = -1;
      }
    }
    if (v6probe >= 0) {
      close(v6probe);
      v4hold = socket(AF_INET, SOCK_STREAM, 0);
      if (v4hold >= 0) {
        setsockopt(v4hold, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        memset(&a4, 0, sizeof a4);
        a4.sin_family = AF_INET;
        a4.sin_port = htons((uint16_t)port);
        a4.sin_addr.s_addr = inet_addr("127.0.0.1");
        if (bind(v4hold, (struct sockaddr *)&a4, sizeof a4) != 0 ||
            listen(v4hold, 1) != 0) {
          close(v4hold);
          v4hold = -1;
        }
      }
    }
    if (v4hold >= 0) {
      pthread_create(&th, NULL, two_live_gets_v6, &port);
      r = sz_io_unsafe_run(race_drop(sz_net_serve(port, serve_path_ok, NULL),
                                     sz_io_sleep_ms(400)));
      pthread_join(th, &ret);
      close(v4hold);
      assert(r.ok);
      assert(ret && strstr((char *)ret, "ok:/x") != NULL);
    }
  }

  /* IPv6 literals skip DNS: http://[::1]:port/x */
  {
    pthread_t th;
    int port = 18579;
    char url[64];
    void *ret = NULL;
    pthread_create(&th, NULL, ipv6_http_once, &port);
    snprintf(url, sizeof url, "http://[::1]:%d/x", port);
    r = sz_io_unsafe_run(fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                                      sz_string_from_cstr(url)));
    pthread_join(th, &ret);
    assert(r.ok);
    assert(ret != NULL);
    assert(strcmp(http_resp_body_cstr(r.value), "ok:/x") == 0);
    assert(http_resp_status(r.value) == 200);
  }

  /* Hostname A NODATA then AAAA ::1, then HTTP on IPv6 loopback. */
  {
    pthread_t th_dns;
    pthread_t th_http;
    int dns_fd;
    int http_port = 18580;
    struct sockaddr_in addr;
    socklen_t alen = sizeof addr;
    char url[80];
    void *http_ret = NULL;
    dns_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dns_fd >= 0);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(bind(dns_fd, (struct sockaddr *)&addr, sizeof addr) == 0);
    alen = sizeof addr;
    assert(getsockname(dns_fd, (struct sockaddr *)&addr, &alen) == 0);
    sz_net_test_set_nameserver("127.0.0.1", (int)ntohs(addr.sin_port));
    pthread_create(&th_http, NULL, ipv6_http_once, &http_port);
    pthread_create(&th_dns, NULL, dns_late_aaaa, &dns_fd);
    snprintf(url, sizeof url, "http://scuzz.test:%d/x", http_port);
    r = sz_io_unsafe_run(fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                                      sz_string_from_cstr(url)));
    pthread_join(th_dns, NULL);
    pthread_join(th_http, &http_ret);
    close(dns_fd);
    sz_net_test_set_nameserver(NULL, 0);
    assert(r.ok);
    assert(http_ret != NULL);
    assert(strcmp(http_resp_body_cstr(r.value), "ok:/x") == 0);
    assert(http_resp_status(r.value) == 200);
  }

  /* Happy Eyeballs: dead A 192.0.2.1 plus AAAA ::1; v6 connect wins. */
  {
    pthread_t th_dns;
    pthread_t th_http;
    int dns_fd;
    int http_port = 18582;
    struct sockaddr_in addr;
    socklen_t alen = sizeof addr;
    char url[80];
    void *http_ret = NULL;
    dns_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dns_fd >= 0);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(bind(dns_fd, (struct sockaddr *)&addr, sizeof addr) == 0);
    alen = sizeof addr;
    assert(getsockname(dns_fd, (struct sockaddr *)&addr, &alen) == 0);
    sz_net_test_set_nameserver("127.0.0.1", (int)ntohs(addr.sin_port));
    pthread_create(&th_http, NULL, ipv6_http_once, &http_port);
    pthread_create(&th_dns, NULL, dns_he_dead_a, &dns_fd);
    snprintf(url, sizeof url, "http://scuzz.test:%d/x", http_port);
    r = sz_io_unsafe_run(fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                                      sz_string_from_cstr(url)));
    pthread_join(th_dns, NULL);
    pthread_join(th_http, &http_ret);
    close(dns_fd);
    sz_net_test_set_nameserver(NULL, 0);
    assert(r.ok);
    assert(http_ret != NULL);
    assert(strcmp(http_resp_body_cstr(r.value), "ok:/x") == 0);
    assert(http_resp_status(r.value) == 200);
  }

  /* Dual-stack DNS: v6 ::1 refused, then A 127.0.0.1 after preference delay. */
  {
    pthread_t th_dns;
    pthread_t th_http;
    int dns_fd;
    int http_port = 18583;
    struct sockaddr_in addr;
    socklen_t alen = sizeof addr;
    char url[80];
    void *http_ret = NULL;
    dns_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dns_fd >= 0);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(bind(dns_fd, (struct sockaddr *)&addr, sizeof addr) == 0);
    alen = sizeof addr;
    assert(getsockname(dns_fd, (struct sockaddr *)&addr, &alen) == 0);
    sz_net_test_set_nameserver("127.0.0.1", (int)ntohs(addr.sin_port));
    pthread_create(&th_http, NULL, ipv4_http_once, &http_port);
    pthread_create(&th_dns, NULL, dns_he_v4_loopback, &dns_fd);
    snprintf(url, sizeof url, "http://scuzz.test:%d/x", http_port);
    r = sz_io_unsafe_run(fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                                      sz_string_from_cstr(url)));
    pthread_join(th_dns, NULL);
    pthread_join(th_http, &http_ret);
    close(dns_fd);
    sz_net_test_set_nameserver(NULL, 0);
    assert(r.ok);
    assert(http_ret != NULL);
    assert(strcmp(http_resp_body_cstr(r.value), "ok:/x") == 0);
    assert(http_resp_status(r.value) == 200);
  }

  /* AAAA NXDOMAIN first, then A 127.0.0.1; GET uses the A record. */
  {
    pthread_t th_dns;
    pthread_t th_http;
    int dns_fd;
    int http_port = 18604;
    struct sockaddr_in addr;
    socklen_t alen = sizeof addr;
    char url[80];
    void *http_ret = NULL;
    dns_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dns_fd >= 0);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(bind(dns_fd, (struct sockaddr *)&addr, sizeof addr) == 0);
    alen = sizeof addr;
    assert(getsockname(dns_fd, (struct sockaddr *)&addr, &alen) == 0);
    sz_net_test_set_nameserver("127.0.0.1", (int)ntohs(addr.sin_port));
    pthread_create(&th_http, NULL, ipv4_http_once, &http_port);
    pthread_create(&th_dns, NULL, dns_aaaa_nxdomain_then_a, &dns_fd);
    snprintf(url, sizeof url, "http://scuzz.test:%d/x", http_port);
    r = sz_io_unsafe_run(fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                                      sz_string_from_cstr(url)));
    pthread_join(th_dns, NULL);
    pthread_join(th_http, &http_ret);
    close(dns_fd);
    sz_net_test_set_nameserver(NULL, 0);
    assert(r.ok);
    assert(http_ret != NULL);
    assert(strcmp(http_resp_body_cstr(r.value), "ok:/x") == 0);
    assert(http_resp_status(r.value) == 200);
  }

  /* TEST-NET-1 blackhole: connect fails in ~1s instead of hanging on the OS. */
  {
    int64_t t0 = sz_clock_monotonic_ms_sync();
    int64_t t1;
    r = sz_io_unsafe_run(
        sz_net_http_get(sz_string_from_cstr("http://192.0.2.1:9/x"), NULL));
    t1 = sz_clock_monotonic_ms_sync();
    assert(!r.ok);
    assert(r.error && (strstr(sz_string_cstr(r.error->message), "timed out") ||
                       strstr(sz_string_cstr(r.error->message), "connect failed")));
    sz_error_free(r.error);
    assert(t1 - t0 < 2500);
  }

  /* Cancelled GET drops the URL and sockets. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    sz_alloc_stats(&base_bytes, &base_count);
    {
      SzString *url = sz_string_from_cstr("http://192.0.2.1:9/x");
      r = sz_io_unsafe_run(
          race_drop(sz_net_http_get(url, NULL), sz_io_sleep_ms(20)));
      sz_release(url);
      assert(r.ok);
    }
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Cancelled serve drops handler env; the port can accept again. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    int port = 18602;
    pthread_t th;
    void *ret = NULL;
    SzString *henv;
    sz_alloc_stats(&base_bytes, &base_count);
    henv = sz_string_from_cstr("henv");
    r = sz_io_unsafe_run(
        race_drop(sz_net_serve(port, serve_path_ok, henv), sz_io_sleep_ms(20)));
    sz_release(henv);
    assert(r.ok);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
    pthread_create(&th, NULL, live_get_client, &port);
    r = sz_io_unsafe_run(sz_net_serve_once(port, serve_path_ok, NULL));
    pthread_join(th, &ret);
    assert(r.ok);
    assert(ret && strstr((char *)ret, "ok:/x") != NULL);
  }

  /* Silent nameserver: DNS fails in ~1s instead of parking on UDP recv. */
  {
    int dns_fd;
    struct sockaddr_in addr;
    socklen_t alen = sizeof addr;
    int64_t t0;
    int64_t t1;
    dns_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dns_fd >= 0);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(bind(dns_fd, (struct sockaddr *)&addr, sizeof addr) == 0);
    alen = sizeof addr;
    assert(getsockname(dns_fd, (struct sockaddr *)&addr, &alen) == 0);
    sz_net_test_set_nameserver("127.0.0.1", (int)ntohs(addr.sin_port));
    t0 = sz_clock_monotonic_ms_sync();
    r = sz_io_unsafe_run(
        sz_net_http_get(sz_string_from_cstr("http://silent.test/x"), NULL));
    t1 = sz_clock_monotonic_ms_sync();
    close(dns_fd);
    sz_net_test_set_nameserver(NULL, 0);
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "DNS timed out"));
    sz_error_free(r.error);
    assert(t1 - t0 >= 900);
    assert(t1 - t0 < 2500);
  }

  /* Peer accepts and never responds: read fails in ~1s instead of hanging. */
  {
    pthread_t th;
    int port = 18584;
    char url[64];
    int64_t t0;
    int64_t t1;
    pthread_create(&th, NULL, ipv4_http_hold, &port);
    snprintf(url, sizeof url, "http://127.0.0.1:%d/x", port);
    t0 = sz_clock_monotonic_ms_sync();
    r = sz_io_unsafe_run(fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                                      sz_string_from_cstr(url)));
    t1 = sz_clock_monotonic_ms_sync();
    pthread_join(th, NULL);
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "read timed out"));
    sz_error_free(r.error);
    assert(t1 - t0 >= 900);
    assert(t1 - t0 < 2500);
  }

  /* An explicit wait permits a slow reply. IO.timeout still cancels it. */
  {
    pthread_t th;
    HttpRespArg arg = {18585, "HTTP/1.0 200 OK\r\nContent-Length: 4\r\n\r\nslow", 1200};
    SzString *key = sz_string_from_cstr("Prefer");
    SzString *value = sz_string_from_cstr("wait=3");
    SzMap *headers = sz_map_set(NULL, key, value, 1);
    sz_release(key);
    sz_release(value);
    assert(sz_net_http_wait_ms(headers, 1000) == 3000);
    pthread_create(&th, NULL, ipv4_http_resp, &arg);
    sleep_us(30000);
    r = sz_io_unsafe_run(sz_net_http_get(sz_string_from_cstr("http://127.0.0.1:18585/x"), headers));
    pthread_join(th, NULL);
    assert(r.ok);
    SzPair *outer = r.value;
    SzPair *inner = outer->right;
    assert(sz_unbox_i64(outer->left) == 200);
    assert(!strcmp(sz_string_cstr(inner->right), "slow"));
    sz_release(r.value);
    arg.port = 18586;
    pthread_create(&th, NULL, ipv4_http_resp, &arg);
    sleep_us(30000);
    r = sz_io_unsafe_run(sz_io_timeout(100, sz_net_http_get(sz_string_from_cstr("http://127.0.0.1:18586/x"), headers)));
    pthread_join(th, NULL);
    assert(!r.ok);
    assert(r.error && !strcmp(sz_string_cstr(r.error->message), "timeout"));
    sz_error_free(r.error);
    sz_release(headers);
    const char *bad[] = {"wait=", "wait=-1", "wait=0", "wait=901", "wait=99999999999999999999999", "wait=3oops", "respond-async"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
      key = sz_string_from_cstr("pReFeR");
      value = sz_string_from_cstr(bad[i]);
      headers = sz_map_set(NULL, key, value, 1);
      sz_release(key);
      sz_release(value);
      assert(sz_net_http_wait_ms(headers, 1000) == 1000);
      sz_release(headers);
    }
  }

  /* Live httpGet DNS parks on UDP poll; a peer fiber runs before the answer. */
  {
    pthread_t th;
    int dns_fd;
    int http_port = 18577;
    struct sockaddr_in addr;
    socklen_t alen = sizeof addr;
    char url[80];
    SzPair *outer;
    SzPair *inner;
    dns_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dns_fd >= 0);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(bind(dns_fd, (struct sockaddr *)&addr, sizeof addr) == 0);
    alen = sizeof addr;
    assert(getsockname(dns_fd, (struct sockaddr *)&addr, &alen) == 0);
    sz_net_test_set_nameserver("127.0.0.1", (int)ntohs(addr.sin_port));
    g_peer_flag = 0;
    pthread_create(&th, NULL, dns_late_a, &dns_fd);
    snprintf(url, sizeof url, "http://scuzz.test:%d?cursor=a%%2Fb#page", http_port);
    r = sz_io_unsafe_run(both_drop(
        sz_net_serve_once(http_port, serve_path_ok, NULL),
        fm_drop(sz_io_sleep_ms(30), after_sleep_dns_http,
                      sz_string_from_cstr(url))));
    pthread_join(th, NULL);
    close(dns_fd);
    sz_net_test_set_nameserver(NULL, 0);
    assert(r.ok);
    outer = (SzPair *)r.value;
    assert(outer && outer->right);
    inner = (SzPair *)outer->right;
    assert(inner && inner->left);
    assert(strcmp(http_resp_body_cstr(inner->left), "ok:/?cursor=a%2Fb") == 0);
    assert(http_resp_status(inner->left) == 200);
  }

  /* CNAME-only answer re-queries the target, then A. */
  {
    pthread_t th;
    int dns_fd;
    int http_port = 18578;
    struct sockaddr_in addr;
    socklen_t alen = sizeof addr;
    char url[80];
    SzPair *outer;
    SzPair *inner;
    dns_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dns_fd >= 0);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(bind(dns_fd, (struct sockaddr *)&addr, sizeof addr) == 0);
    alen = sizeof addr;
    assert(getsockname(dns_fd, (struct sockaddr *)&addr, &alen) == 0);
    sz_net_test_set_nameserver("127.0.0.1", (int)ntohs(addr.sin_port));
    g_peer_flag = 0;
    pthread_create(&th, NULL, dns_late_cname, &dns_fd);
    snprintf(url, sizeof url, "http://scuzz.test:%d/x?q=2#page", http_port);
    r = sz_io_unsafe_run(both_drop(
        sz_net_serve_once(http_port, serve_path_ok, NULL),
        fm_drop(sz_io_sleep_ms(30), after_sleep_dns_http,
                      sz_string_from_cstr(url))));
    pthread_join(th, NULL);
    close(dns_fd);
    sz_net_test_set_nameserver(NULL, 0);
    assert(r.ok);
    outer = (SzPair *)r.value;
    assert(outer && outer->right);
    inner = (SzPair *)outer->right;
    assert(inner && inner->left);
    assert(strcmp(http_resp_body_cstr(inner->left), "ok:/x?q=2") == 0);
    assert(http_resp_status(inner->left) == 200);
  }

  /* Glue A/AAAA in ADDITIONAL is not an answer. */
  {
    pthread_t th;
    int dns_fd;
    struct sockaddr_in addr;
    socklen_t alen = sizeof addr;
    dns_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dns_fd >= 0);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(bind(dns_fd, (struct sockaddr *)&addr, sizeof addr) == 0);
    alen = sizeof addr;
    assert(getsockname(dns_fd, (struct sockaddr *)&addr, &alen) == 0);
    sz_net_test_set_nameserver("127.0.0.1", (int)ntohs(addr.sin_port));
    pthread_create(&th, NULL, dns_glue_only, &dns_fd);
    r = sz_io_unsafe_run(
        sz_net_http_get(sz_string_from_cstr("http://scuzz.test/x"), NULL));
    pthread_join(th, NULL);
    close(dns_fd);
    sz_net_test_set_nameserver(NULL, 0);
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "DNS failed"));
    sz_error_free(r.error);
  }

  /* Answer from a different UDP source port is ignored. */
  {
    pthread_t th;
    int dns_fd;
    struct sockaddr_in addr;
    socklen_t alen = sizeof addr;
    int64_t t0;
    int64_t t1;
    dns_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dns_fd >= 0);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    assert(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(bind(dns_fd, (struct sockaddr *)&addr, sizeof addr) == 0);
    alen = sizeof addr;
    assert(getsockname(dns_fd, (struct sockaddr *)&addr, &alen) == 0);
    sz_net_test_set_nameserver("127.0.0.1", (int)ntohs(addr.sin_port));
    pthread_create(&th, NULL, dns_wrong_src, &dns_fd);
    t0 = sz_clock_monotonic_ms_sync();
    r = sz_io_unsafe_run(
        sz_net_http_get(sz_string_from_cstr("http://silent.test/x"), NULL));
    t1 = sz_clock_monotonic_ms_sync();
    pthread_join(th, NULL);
    close(dns_fd);
    sz_net_test_set_nameserver(NULL, 0);
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "DNS timed out"));
    sz_error_free(r.error);
    assert(t1 - t0 >= 900);
    assert(t1 - t0 < 2500);
  }

  /* URL: CR/LF, userinfo, and port out of range fail in get_start. */
  {
    r = sz_io_unsafe_run(
        sz_net_http_get(sz_string_from_cstr("http://127.0.0.1/\r\nHost: x"), NULL));
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "invalid URL"));
    sz_error_free(r.error);
    r = sz_io_unsafe_run(
        sz_net_http_get(sz_string_from_cstr("http://user@host/"), NULL));
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "invalid URL"));
    sz_error_free(r.error);
    r = sz_io_unsafe_run(
        sz_net_http_get(sz_string_from_cstr("http://127.0.0.1:99999/"), NULL));
    assert(!r.ok);
    assert(r.error && strstr(sz_string_cstr(r.error->message), "invalid port"));
    sz_error_free(r.error);
  }

  /* Content-Length complete without close: httpGet succeeds before EOF. */
  {
    pthread_t th;
    int port = 18594;
    char url[64];
    int64_t t0;
    int64_t t1;
    pthread_create(&th, NULL, ipv4_http_hold_complete, &port);
    snprintf(url, sizeof url, "http://127.0.0.1:%d/x", port);
    t0 = sz_clock_monotonic_ms_sync();
    r = sz_io_unsafe_run(fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                                      sz_string_from_cstr(url)));
    t1 = sz_clock_monotonic_ms_sync();
    pthread_join(th, NULL);
    assert(r.ok);
    assert(strcmp(http_resp_body_cstr(r.value), "ok:/x") == 0);
    assert(http_resp_status(r.value) == 200);
    sz_release(r.value);
    assert(t1 - t0 < 900);
  }

  /* Repeated Link fields retain each value in wire order. */
  {
    pthread_t th;
    char url[64];
    HttpRespArg arg = {0};
    arg.port = 18623;
    arg.resp = "HTTP/1.0 200 OK\r\nLink: </prev>; rel=prev\r\n"
               "Link: </next>; rel=next\r\nlink: </last>; rel=last\r\n"
               "Content-Length: 5\r\n\r\nok:/x";
    snprintf(url, sizeof url, "http://127.0.0.1:%d/x", arg.port);
    pthread_create(&th, NULL, ipv4_http_resp, &arg);
    r = sz_io_unsafe_run(fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                                sz_string_from_cstr(url)));
    pthread_join(th, NULL);
    assert(r.ok);
    assert(strcmp(http_resp_hdr(r.value, "Link"),
                  "</prev>; rel=prev,</next>; rel=next,</last>; rel=last") == 0);
    sz_release(r.value);
  }

  /* Duplicate Content-Length is malformed. */
  {
    pthread_t th;
    int port = 18623;
    char url[64];
    HttpRespArg arg = {0};
    arg.port = port;
    arg.resp = "HTTP/1.0 200 OK\r\nContent-Length: 5\r\nContent-Length: 5\r\n\r\nok:/x";
    snprintf(url, sizeof url, "http://127.0.0.1:%d/x", port);
    pthread_create(&th, NULL, ipv4_http_resp, &arg);
    r = sz_io_unsafe_run(fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                                      sz_string_from_cstr(url)));
    pthread_join(th, NULL);
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "malformed response") !=
               NULL);
    sz_error_free(r.error);
  }

  /* Transfer-Encoding with OWS around the name is still rejected. */
  {
    pthread_t th;
    int port = 18624;
    char url[64];
    HttpRespArg arg = {0};
    arg.port = port;
    arg.resp = "HTTP/1.0 200 OK\r\nTransfer-Encoding : chunked\r\n\r\n"
               "5\r\nok:/x\r\n0\r\n\r\n";
    snprintf(url, sizeof url, "http://127.0.0.1:%d/x", port);
    pthread_create(&th, NULL, ipv4_http_resp, &arg);
    r = sz_io_unsafe_run(fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                                      sz_string_from_cstr(url)));
    pthread_join(th, NULL);
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "chunked") != NULL);
    sz_error_free(r.error);
  }

  /* Non-2xx returns status and body. */
  {
    pthread_t th;
    int port = 18595;
    char url[64];
    pthread_create(&th, NULL, ipv4_http_404, &port);
    snprintf(url, sizeof url, "http://127.0.0.1:%d/x", port);
    r = sz_io_unsafe_run(fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                                      sz_string_from_cstr(url)));
    pthread_join(th, NULL);
    assert(r.ok);
    assert(http_resp_status(r.value) == 404);
    assert(strcmp(http_resp_body_cstr(r.value), "err") == 0);
    sz_release(r.value);
  }

  /* Peer RST after accept: IO fails; process stays alive (no SIGPIPE). */
  {
    pthread_t th;
    int port = 18596;
    char url[64];
    pthread_create(&th, NULL, ipv4_http_rst, &port);
    snprintf(url, sizeof url, "http://127.0.0.1:%d/x", port);
    r = sz_io_unsafe_run(fm_drop(sz_io_sleep_ms(30), after_sleep_http,
                                      sz_string_from_cstr(url)));
    pthread_join(th, NULL);
    assert(!r.ok);
    assert(r.error &&
           (strstr(sz_string_cstr(r.error->message), "write failed") ||
            strstr(sz_string_cstr(r.error->message), "connect failed") ||
            strstr(sz_string_cstr(r.error->message), "read failed")));
    sz_error_free(r.error);
  }

  /* Live Sys.readLine leftover: one write, two lines. */
  {
    int fds[2];
    int saved = dup(STDIN_FILENO);
    assert(saved >= 0);
    assert(pipe(fds) == 0);
    assert(dup2(fds[0], STDIN_FILENO) == 0);
    close(fds[0]);
    assert(write(fds[1], "a\nb\n", 4) == 4);
    close(fds[1]);
    r = sz_io_unsafe_run(sz_sys_read_line());
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "a") == 0);
    r = sz_io_unsafe_run(sz_sys_read_line());
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "b") == 0);
    assert(dup2(saved, STDIN_FILENO) == 0);
    close(saved);
  }

  /* Live Sys.readLine parks; a peer fiber runs before stdin is written. */
  {
    pthread_t th;
    int fds[2];
    int saved = dup(STDIN_FILENO);
    int wr;
    SzPair *pair;
    assert(saved >= 0);
    assert(pipe(fds) == 0);
    assert(dup2(fds[0], STDIN_FILENO) == 0);
    close(fds[0]);
    wr = fds[1];
    g_peer_flag = 0;
    pthread_create(&th, NULL, stdin_late_write, &wr);
    r = sz_io_unsafe_run(both_drop(
        sz_sys_read_line(),
        fm_drop(sz_io_println_cstr("peer"), assert_peer_quiet, NULL)));
    pthread_join(th, NULL);
    assert(dup2(saved, STDIN_FILENO) == 0);
    close(saved);
    close(wr);
    assert(r.ok);
    pair = (SzPair *)r.value;
    assert(pair && pair->left);
    assert(strcmp(sz_string_cstr((SzString *)pair->left), "hello") == 0);
    sz_pair_free(pair);
  }

  /* Alloc accounting: live_count returns to baseline after free. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    void *p;
    void *z;
    sz_alloc_stats(&base_bytes, &base_count);
    p = sz_alloc(128);
    assert(p);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count + 1);
    assert(live_bytes == base_bytes + 128);
    z = sz_alloc_zero(64);
    assert(z);
    assert(((unsigned char *)z)[0] == 0);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count + 2);
    assert(live_bytes == base_bytes + 128 + 64);
    sz_free(p);
    sz_free(z);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
    sz_alloc_reset_stats();
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* List spine free: cons cells go away; heads stay with the caller. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *s = sz_string_from_cstr("milk");
    SzList *xs;
    sz_alloc_stats(&base_bytes, &base_count);
    xs = sz_list_cons(s, sz_list_nil());
    sz_list_free(xs);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
    sz_string_free(s);
  }

  /* List.filter: keep order, share heads, drop unmatched. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("a");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_cons(c, sz_list_nil())));
    SzList *ys;
    ys = sz_list_filter(xs, keep_not_b, NULL);
    assert(sz_list_len(ys) == 2);
    assert(ys->head == a);
    assert(ys->tail && ys->tail->head == c);
    assert(sz_list_len(xs) == 3);
    sz_list_free(ys);
    ys = sz_list_filter(xs, keep_none, NULL);
    assert(sz_list_is_empty(ys));
    sz_list_free(ys);
    ys = sz_list_filter(NULL, keep_not_b, NULL);
    assert(sz_list_is_empty(ys));
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
  }

  /* List.map: new spine, mapped heads, empty stays empty. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_nil()));
    SzList *ys;
    SzList *id;
    ys = sz_list_map(xs, map_bang, NULL);
    assert(sz_list_len(ys) == 2);
    assert(strcmp(sz_string_cstr((SzString *)ys->head), "a!") == 0);
    assert(ys->tail && strcmp(sz_string_cstr((SzString *)ys->tail->head), "b!") == 0);
    assert(ys->head != a);
    id = sz_list_map(xs, map_id, NULL);
    assert(id->head == a);
    assert(id->tail && id->tail->head == b);
    sz_list_free(ys);
    sz_list_free(id);
    ys = sz_list_map(NULL, map_bang, NULL);
    assert(sz_list_is_empty(ys));
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
  }

  /* List.flatMap: mapper lists concatenate. Empty mapper cells drop. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_nil()));
    SzList *ys;
    ys = sz_list_flat_map(xs, map_dup_list, NULL);
    assert(sz_list_len(ys) == 4);
    assert(ys->head == a);
    assert(ys->tail && ys->tail->head == a);
    assert(ys->tail->tail && ys->tail->tail->head == b);
    sz_list_free(ys);
    ys = sz_list_flat_map(xs, map_empty_list, NULL);
    assert(sz_list_is_empty(ys));
    sz_list_free(ys);
    ys = sz_list_flat_map(NULL, map_dup_list, NULL);
    assert(sz_list_is_empty(ys));
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
  }

  /* List.padTo: n <= len shares; n > len appends fill. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *z = sz_string_from_cstr("z");
    SzList *xs = sz_list_cons(a, sz_list_nil());
    SzList *ys;
    ys = sz_list_pad_to(xs, 3, z);
    assert(sz_list_len(ys) == 3);
    assert(ys->head == a);
    assert(ys->tail && ys->tail->head == z);
    assert(ys->tail->tail && ys->tail->tail->head == z);
    sz_list_free(ys);
    ys = sz_list_pad_to(xs, 1, z);
    assert(sz_list_len(ys) == 1);
    assert(ys->head == a);
    sz_list_free(ys);
    ys = sz_list_pad_to(xs, 0, z);
    assert(sz_list_len(ys) == 1);
    sz_list_free(ys);
    ys = sz_list_pad_to(NULL, 2, z);
    assert(sz_list_len(ys) == 2);
    assert(ys->head == z);
    sz_list_free(ys);
    assert(sz_list_non_empty(xs) == 1);
    assert(sz_list_non_empty(NULL) == 0);
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(z);
  }

  /* List.range: [from, until). Empty when until <= from. */
  {
    SzList *xs;
    xs = sz_list_range(1, 4);
    assert(sz_list_len(xs) == 3);
    assert(sz_unbox_i64(sz_list_head(xs)) == 1);
    assert(sz_unbox_i64(sz_list_at(xs, 2)) == 3);
    sz_list_free(xs);
    xs = sz_list_range(5, 5);
    assert(sz_list_is_empty(xs));
    xs = sz_list_range(3, 1);
    assert(sz_list_is_empty(xs));
    xs = sz_list_range(-1, 2);
    assert(sz_list_len(xs) == 3);
    assert(sz_unbox_i64(sz_list_head(xs)) == -1);
    sz_list_free(xs);
  }

  /* List.tabulate: f(0)..f(n-1). n <= 0 is empty. */
  {
    SzList *ys;
    ys = sz_list_tabulate(3, map_int_to_str, NULL);
    assert(sz_list_len(ys) == 3);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(ys)), "0") == 0);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_at(ys, 2)), "2") == 0);
    sz_list_free(ys);
    ys = sz_list_tabulate(0, map_int_to_str, NULL);
    assert(sz_list_is_empty(ys));
    ys = sz_list_tabulate(-2, map_int_to_str, NULL);
    assert(sz_list_is_empty(ys));
  }

  /* List.intersperse: insert x between cells. Empty/one share. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("c");
    SzString *sep = sz_string_from_cstr("|");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_cons(c, sz_list_nil())));
    SzList *ys;
    ys = sz_list_intersperse(xs, sep);
    assert(sz_list_len(ys) == 5);
    assert(ys->head == a);
    assert(ys->tail && ys->tail->head == sep);
    assert(ys->tail->tail && ys->tail->tail->head == b);
    sz_list_free(ys);
    {
      SzList *one = sz_list_cons(a, sz_list_nil());
      ys = sz_list_intersperse(one, sep);
      assert(sz_list_len(ys) == 1);
      assert(ys->head == a);
      sz_list_free(ys);
      sz_list_free(one);
    }
    ys = sz_list_intersperse(NULL, sep);
    assert(sz_list_is_empty(ys));
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
    sz_string_free(sep);
  }

  /* List.grouped: chunks of n. Last chunk may be short. n <= 0 is empty. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("c");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_cons(c, sz_list_nil())));
    SzList *gs;
    SzList *g0;
    SzList *g1;
    gs = sz_list_grouped(xs, 2);
    assert(sz_list_len(gs) == 2);
    g0 = (SzList *)sz_list_head(gs);
    assert(sz_list_len(g0) == 2);
    assert(g0->head == a);
    assert(g0->tail && g0->tail->head == b);
    g1 = (SzList *)sz_list_at(gs, 1);
    assert(sz_list_len(g1) == 1);
    assert(g1->head == c);
    sz_list_free(gs);
    gs = sz_list_grouped(xs, 0);
    assert(sz_list_is_empty(gs));
    gs = sz_list_grouped(xs, -1);
    assert(sz_list_is_empty(gs));
    gs = sz_list_grouped(NULL, 2);
    assert(sz_list_is_empty(gs));
    gs = sz_list_grouped(xs, 5);
    assert(sz_list_len(gs) == 1);
    assert(sz_list_len((SzList *)sz_list_head(gs)) == 3);
    sz_list_free(gs);
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
  }

  /* List.sliding: windows of n. n > len or n <= 0 is empty. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("c");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_cons(c, sz_list_nil())));
    SzList *ws;
    SzList *w0;
    SzList *w1;
    ws = sz_list_sliding(xs, 2);
    assert(sz_list_len(ws) == 2);
    w0 = (SzList *)sz_list_head(ws);
    assert(sz_list_len(w0) == 2);
    assert(w0->head == a);
    assert(w0->tail && w0->tail->head == b);
    w1 = (SzList *)sz_list_at(ws, 1);
    assert(sz_list_len(w1) == 2);
    assert(w1->head == b);
    assert(w1->tail && w1->tail->head == c);
    sz_list_free(ws);
    ws = sz_list_sliding(xs, 3);
    assert(sz_list_len(ws) == 1);
    assert(sz_list_len((SzList *)sz_list_head(ws)) == 3);
    sz_list_free(ws);
    ws = sz_list_sliding(xs, 4);
    assert(sz_list_is_empty(ws));
    ws = sz_list_sliding(xs, 0);
    assert(sz_list_is_empty(ws));
    ws = sz_list_sliding(NULL, 2);
    assert(sz_list_is_empty(ws));
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
  }

  /* List.slice: [from, until). Negative is 0. until <= from is empty. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("c");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_cons(c, sz_list_nil())));
    SzList *ys;
    ys = sz_list_slice(xs, 1, 3);
    assert(sz_list_len(ys) == 2);
    assert(ys->head == b);
    assert(ys->tail && ys->tail->head == c);
    sz_list_free(ys);
    ys = sz_list_slice(xs, 0, 3);
    assert(sz_list_len(ys) == 3);
    sz_list_free(ys);
    ys = sz_list_slice(xs, 2, 2);
    assert(sz_list_is_empty(ys));
    ys = sz_list_slice(xs, -1, 1);
    assert(sz_list_len(ys) == 1);
    assert(ys->head == a);
    sz_list_free(ys);
    ys = sz_list_slice(xs, 1, 9);
    assert(sz_list_len(ys) == 2);
    sz_list_free(ys);
    ys = sz_list_slice(NULL, 0, 2);
    assert(sz_list_is_empty(ys));
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
  }

  /* List.indices: boxed 0 .. len-1. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_nil()));
    SzList *ix = sz_list_indices(xs);
    SzList *empty;
    assert(sz_list_len(ix) == 2);
    assert(sz_unbox_i64(ix->head) == 0);
    assert(ix->tail && sz_unbox_i64(ix->tail->head) == 1);
    sz_list_free(ix);
    empty = sz_list_indices(NULL);
    assert(sz_list_is_empty(empty));
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
  }

  /* List.indexWhere / lastIndexWhere: first/last match or -1. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("c");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_cons(c, sz_list_nil())));
    assert(sz_list_index_where(xs, keep_not_b, NULL) == 0);
    assert(sz_list_last_index_where(xs, keep_not_b, NULL) == 2);
    assert(sz_list_index_where(NULL, keep_not_b, NULL) == -1);
    assert(sz_list_last_index_where(NULL, keep_not_b, NULL) == -1);
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
  }

  /* List.append retains the element. The caller drops their ref. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *a;
    SzString *b;
    SzList *xs;
    SzList *ys;
    sz_alloc_stats(&base_bytes, &base_count);
    a = sz_string_from_cstr("milk");
    b = sz_string_from_cstr("f");
    xs = sz_list_cons(a, sz_list_nil());
    ys = sz_list_append(xs, b);
    sz_release(xs);
    assert(sz_list_len(ys) == 2);
    assert(ys->head == a);
    assert(ys->tail && ys->tail->head == b);
    sz_list_free(ys);
    sz_string_free(a);
    sz_string_free(b);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* List.setAt: replace in bounds; past-end and negative keep the list. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("c");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_nil()));
    SzList *ys;
    ys = sz_list_set_at(xs, 0, c);
    assert(sz_list_len(ys) == 2);
    assert(ys->head == c);
    assert(ys->tail && ys->tail->head == b);
    assert(xs->head == a);
    sz_list_free(ys);
    ys = sz_list_set_at(xs, 1, c);
    assert(sz_list_len(ys) == 2);
    assert(ys->head == a);
    assert(ys->tail && ys->tail->head == c);
    sz_list_free(ys);
    ys = sz_list_set_at(xs, 2, c);
    assert(ys == xs);
    sz_release(ys);
    ys = sz_list_set_at(xs, -1, c);
    assert(ys == xs);
    sz_release(ys);
    ys = sz_list_set_at(NULL, 0, c);
    assert(sz_list_is_empty(ys));
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
  }

  /* List.take: prefix spine; n <= 0 is empty. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("c");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_cons(c, sz_list_nil())));
    SzList *ys;
    ys = sz_list_take(xs, 2);
    assert(sz_list_len(ys) == 2);
    assert(ys->head == a);
    assert(ys->tail && ys->tail->head == b);
    assert(sz_list_len(xs) == 3);
    sz_list_free(ys);
    ys = sz_list_take(xs, 0);
    assert(sz_list_is_empty(ys));
    ys = sz_list_take(NULL, 2);
    assert(sz_list_is_empty(ys));
    ys = sz_list_take(xs, 9);
    assert(sz_list_len(ys) == 3);
    assert(ys->head == a);
    sz_list_free(ys);
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
  }

  /* List.drop: shared suffix; n <= 0 retains xs. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("c");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_cons(c, sz_list_nil())));
    SzList *ys;
    ys = sz_list_drop(xs, 1);
    assert(sz_list_len(ys) == 2);
    assert(ys->head == b);
    assert(ys->tail && ys->tail->head == c);
    sz_list_free(ys);
    ys = sz_list_drop(xs, 0);
    assert(ys == xs);
    sz_release(ys);
    ys = sz_list_drop(xs, 9);
    assert(sz_list_is_empty(ys));
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
  }

  /* List.takeRight / dropRight: suffix / prefix; n <= 0 matches take / drop. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("c");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_cons(c, sz_list_nil())));
    SzList *ys;
    ys = sz_list_take_right(xs, 2);
    assert(sz_list_len(ys) == 2);
    assert(ys->head == b);
    assert(ys->tail && ys->tail->head == c);
    sz_list_free(ys);
    ys = sz_list_take_right(xs, 0);
    assert(sz_list_is_empty(ys));
    ys = sz_list_take_right(NULL, 2);
    assert(sz_list_is_empty(ys));
    ys = sz_list_take_right(xs, 9);
    assert(ys == xs);
    sz_release(ys);
    ys = sz_list_drop_right(xs, 1);
    assert(sz_list_len(ys) == 2);
    assert(ys->head == a);
    assert(ys->tail && ys->tail->head == b);
    sz_list_free(ys);
    ys = sz_list_drop_right(xs, 0);
    assert(ys == xs);
    sz_release(ys);
    ys = sz_list_drop_right(xs, 9);
    assert(sz_list_is_empty(ys));
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
  }

  /* List.init / last: drop last; last as one cell. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("c");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_cons(c, sz_list_nil())));
    SzList *ys;
    ys = sz_list_init(xs);
    assert(sz_list_len(ys) == 2);
    assert(ys->head == a);
    assert(ys->tail && ys->tail->head == b);
    sz_list_free(ys);
    {
      SzList *one = sz_list_cons(a, sz_list_nil());
      ys = sz_list_init(one);
      assert(sz_list_is_empty(ys));
      sz_list_free(one);
    }
    ys = sz_list_init(NULL);
    assert(sz_list_is_empty(ys));
    ys = sz_list_last(xs);
    assert(sz_list_len(ys) == 1);
    assert(ys->head == c);
    sz_list_free(ys);
    ys = sz_list_last(NULL);
    assert(sz_list_is_empty(ys));
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
  }

  /* List.getOrElse: index or default. List.fill: n copies. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *miss = sz_string_from_cstr("z");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_nil()));
    SzList *ys;
    assert(sz_list_get_or(xs, 0, miss) == a);
    assert(sz_list_get_or(xs, 1, miss) == b);
    assert(sz_list_get_or(xs, 2, miss) == miss);
    assert(sz_list_get_or(xs, -1, miss) == miss);
    assert(sz_list_get_or(NULL, 0, miss) == miss);
    ys = sz_list_fill(3, a);
    assert(sz_list_len(ys) == 3);
    assert(ys->head == a);
    assert(ys->tail && ys->tail->head == a);
    sz_list_free(ys);
    ys = sz_list_fill(0, a);
    assert(sz_list_is_empty(ys));
    ys = sz_list_fill(-1, a);
    assert(sz_list_is_empty(ys));
    ys = sz_list_fill(1, b);
    assert(sz_list_len(ys) == 1);
    assert(ys->head == b);
    sz_list_free(ys);
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(miss);
  }
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("c");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_cons(c, sz_list_nil())));
    SzList *ys;
    ys = sz_list_find(xs, keep_not_b, NULL);
    assert(sz_list_len(ys) == 1);
    assert(ys->head == a);
    sz_list_free(ys);
    ys = sz_list_find(xs, keep_none, NULL);
    assert(sz_list_is_empty(ys));
    assert(sz_list_exists(xs, keep_not_b, NULL) == 1);
    assert(sz_list_exists(xs, keep_none, NULL) == 0);
    assert(sz_list_exists(NULL, keep_not_b, NULL) == 0);
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
  }

  /* List.takeWhile / dropWhile / forall: prefix, suffix, all-match. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("c");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_cons(c, sz_list_nil())));
    SzList *ys;
    ys = sz_list_takewhile(xs, keep_not_b, NULL);
    assert(sz_list_len(ys) == 1);
    assert(ys->head == a);
    sz_list_free(ys);
    ys = sz_list_takewhile(xs, keep_none, NULL);
    assert(sz_list_is_empty(ys));
    ys = sz_list_takewhile(NULL, keep_not_b, NULL);
    assert(sz_list_is_empty(ys));
    ys = sz_list_dropwhile(xs, keep_not_b, NULL);
    assert(sz_list_len(ys) == 2);
    assert(ys->head == b);
    assert(ys->tail && ys->tail->head == c);
    sz_list_free(ys);
    ys = sz_list_dropwhile(xs, keep_none, NULL);
    assert(ys == xs);
    sz_release(ys);
    ys = sz_list_dropwhile(NULL, keep_not_b, NULL);
    assert(sz_list_is_empty(ys));
    assert(sz_list_forall(xs, keep_not_b, NULL) == 0);
    assert(sz_list_forall(xs, keep_none, NULL) == 0);
    assert(sz_list_forall(NULL, keep_not_b, NULL) == 1);
    {
      SzList *as = sz_list_cons(a, NULL);
      assert(sz_list_forall(as, keep_not_b, NULL) == 1);
      sz_list_free(as);
    }
    assert(sz_list_count(xs, keep_not_b, NULL) == 2);
    assert(sz_list_count(xs, keep_none, NULL) == 0);
    assert(sz_list_count(NULL, keep_not_b, NULL) == 0);
    ys = sz_list_filter_not(xs, keep_not_b, NULL);
    assert(sz_list_len(ys) == 1);
    assert(ys->head == b);
    sz_list_free(ys);
    ys = sz_list_filter_not(xs, keep_none, NULL);
    assert(sz_list_len(ys) == 3);
    sz_list_free(ys);
    ys = sz_list_filter_not(NULL, keep_not_b, NULL);
    assert(sz_list_is_empty(ys));
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
  }

  /* List.splitAt / span / partition: two lists packed as List[List]. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("c");
    SzList *xs = sz_list_cons(a, sz_list_cons(b, sz_list_cons(c, sz_list_nil())));
    SzList *pair;
    SzList *left;
    SzList *right;
    pair = sz_list_split_at(xs, 1);
    assert(sz_list_len(pair) == 2);
    left = (SzList *)sz_list_head(pair);
    right = (SzList *)sz_list_head(sz_list_tail(pair));
    assert(sz_list_len(left) == 1);
    assert(left->head == a);
    assert(sz_list_len(right) == 2);
    assert(right->head == b);
    assert(right->tail && right->tail->head == c);
    sz_list_free(pair);
    pair = sz_list_split_at(xs, 0);
    left = (SzList *)sz_list_head(pair);
    right = (SzList *)sz_list_head(sz_list_tail(pair));
    assert(sz_list_is_empty(left));
    assert(right == xs);
    sz_list_free(pair);
    pair = sz_list_span(xs, keep_not_b, NULL);
    left = (SzList *)sz_list_head(pair);
    right = (SzList *)sz_list_head(sz_list_tail(pair));
    assert(sz_list_len(left) == 1);
    assert(left->head == a);
    assert(sz_list_len(right) == 2);
    assert(right->head == b);
    sz_list_free(pair);
    pair = sz_list_partition(xs, keep_not_b, NULL);
    left = (SzList *)sz_list_head(pair);
    right = (SzList *)sz_list_head(sz_list_tail(pair));
    assert(sz_list_len(left) == 2);
    assert(left->head == a);
    assert(left->tail && left->tail->head == c);
    assert(sz_list_len(right) == 1);
    assert(right->head == b);
    sz_list_free(pair);
    pair = sz_list_split_at(NULL, 1);
    assert(sz_list_len(pair) == 2);
    assert(sz_list_is_empty((SzList *)sz_list_head(pair)));
    assert(sz_list_is_empty((SzList *)sz_list_head(sz_list_tail(pair))));
    sz_list_free(pair);
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
  }

  /* List.inits / tails: prefixes and suffixes including empty. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *a;
    SzString *b;
    SzString *c;
    SzList *xs;
    SzList *tmp;
    SzList *gs;
    SzList *g0;
    SzList *g1;
    SzList *glast;
    sz_alloc_stats(&base_bytes, &base_count);
    a = sz_string_from_cstr("a");
    b = sz_string_from_cstr("b");
    c = sz_string_from_cstr("c");
    xs = sz_list_cons(a, NULL);
    tmp = sz_list_append(xs, b);
    sz_release(xs);
    xs = sz_list_append(tmp, c);
    sz_release(tmp);
    gs = sz_list_inits(xs);
    assert(sz_list_len(gs) == 4);
    g0 = (SzList *)sz_list_head(gs);
    assert(sz_list_is_empty(g0));
    g1 = (SzList *)sz_list_at(gs, 1);
    assert(sz_list_len(g1) == 1);
    assert(g1->head == a);
    glast = (SzList *)sz_list_at(gs, 3);
    assert(sz_list_len(glast) == 3);
    assert(glast->head == a);
    sz_list_free(gs);
    gs = sz_list_tails(xs);
    assert(sz_list_len(gs) == 4);
    g0 = (SzList *)sz_list_head(gs);
    assert(sz_list_len(g0) == 3);
    assert(g0->head == a);
    glast = (SzList *)sz_list_at(gs, 3);
    assert(sz_list_is_empty(glast));
    g1 = (SzList *)sz_list_at(gs, 1);
    assert(sz_list_len(g1) == 2);
    assert(g1->head == b);
    sz_list_free(gs);
    gs = sz_list_inits(NULL);
    assert(sz_list_len(gs) == 1);
    assert(sz_list_is_empty((SzList *)sz_list_head(gs)));
    sz_list_free(gs);
    gs = sz_list_tails(NULL);
    assert(sz_list_len(gs) == 1);
    assert(sz_list_is_empty((SzList *)sz_list_head(gs)));
    sz_list_free(gs);
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* List.zip / zipAll / unzip / transpose: zip cells as (A, B) pairs. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *a;
    SzString *b;
    SzString *c;
    SzString *one;
    SzString *two;
    SzString *nine;
    SzString *zee;
    SzList *xs;
    SzList *ys;
    SzList *tmp;
    SzList *zs;
    SzPair *pair;
    SzPair *uz;
    SzList *g0;
    SzList *g1;
    SzList *rows;
    SzList *row0;
    SzList *row1;
    sz_alloc_stats(&base_bytes, &base_count);
    a = sz_string_from_cstr("a");
    b = sz_string_from_cstr("b");
    c = sz_string_from_cstr("c");
    one = sz_string_from_cstr("1");
    two = sz_string_from_cstr("2");
    nine = sz_string_from_cstr("9");
    zee = sz_string_from_cstr("z");
    xs = sz_list_cons(a, NULL);
    tmp = sz_list_append(xs, b);
    sz_release(xs);
    xs = sz_list_append(tmp, c);
    sz_release(tmp);
    ys = sz_list_cons(one, NULL);
    tmp = sz_list_append(ys, two);
    sz_release(ys);
    ys = tmp;
    zs = sz_list_zip(xs, ys);
    assert(sz_list_len(zs) == 2);
    pair = (SzPair *)sz_list_head(zs);
    assert(pair->left == a);
    assert(pair->right == one);
    pair = (SzPair *)sz_list_at(zs, 1);
    assert(pair->left == b);
    assert(pair->right == two);
    sz_list_free(zs);
    zs = sz_list_zip(xs, NULL);
    assert(sz_list_is_empty(zs));
    zs = sz_list_zip(NULL, ys);
    assert(sz_list_is_empty(zs));
    zs = sz_list_zip(NULL, NULL);
    assert(sz_list_is_empty(zs));
    zs = sz_list_interleave(xs, ys);
    assert(sz_list_len(zs) == 5);
    assert(sz_list_head(zs) == a);
    assert(sz_list_at(zs, 1) == one);
    assert(sz_list_at(zs, 2) == b);
    assert(sz_list_at(zs, 3) == two);
    assert(sz_list_at(zs, 4) == c);
    sz_list_free(zs);
    zs = sz_list_interleave(NULL, ys);
    assert(sz_list_len(zs) == 2);
    assert(sz_list_head(zs) == one);
    sz_list_free(zs);
    zs = sz_list_interleave(xs, NULL);
    assert(sz_list_len(zs) == 3);
    assert(sz_list_head(zs) == a);
    sz_list_free(zs);
    zs = sz_list_interleave(NULL, NULL);
    assert(sz_list_is_empty(zs));
    zs = sz_list_zip_all(xs, ys, zee, nine);
    assert(sz_list_len(zs) == 3);
    pair = (SzPair *)sz_list_at(zs, 2);
    assert(pair->left == c);
    assert(pair->right == nine);
    sz_list_free(zs);
    zs = sz_list_zip_all(ys, xs, zee, nine);
    assert(sz_list_len(zs) == 3);
    pair = (SzPair *)sz_list_at(zs, 2);
    assert(pair->left == zee);
    assert(pair->right == c);
    sz_list_free(zs);
    zs = sz_list_zip_all(NULL, NULL, zee, nine);
    assert(sz_list_is_empty(zs));
    zs = sz_list_zip(xs, ys);
    uz = sz_list_unzip(zs);
    sz_list_free(zs);
    g0 = (SzList *)uz->left;
    g1 = (SzList *)uz->right;
    assert(sz_list_len(g0) == 2);
    assert(g0->head == a);
    assert(sz_list_at(g0, 1) == b);
    assert(sz_list_len(g1) == 2);
    assert(g1->head == one);
    assert(sz_list_at(g1, 1) == two);
    sz_pair_free(uz);
    uz = sz_list_unzip(NULL);
    assert(sz_list_is_empty((SzList *)uz->left));
    assert(sz_list_is_empty((SzList *)uz->right));
    sz_pair_free(uz);
    zs = sz_list_cons(NULL, NULL);
    uz = sz_list_unzip(zs);
    sz_list_free(zs);
    assert(sz_list_is_empty((SzList *)uz->left));
    assert(sz_list_is_empty((SzList *)uz->right));
    sz_pair_free(uz);
    row0 = sz_list_cons(a, NULL);
    tmp = sz_list_append(row0, b);
    sz_release(row0);
    row0 = sz_list_append(tmp, c);
    sz_release(tmp);
    row1 = sz_list_cons(one, NULL);
    tmp = sz_list_append(row1, two);
    sz_release(row1);
    row1 = tmp;
    rows = sz_list_cons(row0, NULL);
    tmp = sz_list_append(rows, row1);
    sz_release(rows);
    sz_release(row0);
    sz_release(row1);
    rows = tmp;
    zs = sz_list_transpose(rows);
    assert(sz_list_len(zs) == 2);
    g0 = (SzList *)sz_list_head(zs);
    g1 = (SzList *)sz_list_at(zs, 1);
    assert(sz_list_len(g0) == 2);
    assert(g0->head == a);
    assert(sz_list_at(g0, 1) == one);
    assert(sz_list_len(g1) == 2);
    assert(g1->head == b);
    assert(sz_list_at(g1, 1) == two);
    sz_list_free(zs);
    zs = sz_list_transpose(NULL);
    assert(sz_list_is_empty(zs));
    tmp = sz_list_cons(NULL, NULL);
    zs = sz_list_transpose(tmp);
    sz_list_free(tmp);
    assert(sz_list_is_empty(zs));
    sz_list_free(rows);
    sz_list_free(xs);
    sz_list_free(ys);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
    sz_string_free(one);
    sz_string_free(two);
    sz_string_free(nine);
    sz_string_free(zee);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* List.zipWithIndex / foldLeft / foldRight. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *a;
    SzString *b;
    SzString *bang;
    SzList *xs;
    SzList *tmp;
    SzList *zix;
    SzPair *pair;
    void *n1;
    void *n2;
    void *n3;
    void *z0;
    void *sum;
    SzList *ns;
    SzString *folded;
    sz_alloc_stats(&base_bytes, &base_count);
    a = sz_string_from_cstr("a");
    b = sz_string_from_cstr("b");
    bang = sz_string_from_cstr("!");
    xs = sz_list_cons(a, NULL);
    tmp = sz_list_append(xs, b);
    sz_release(xs);
    xs = tmp;
    zix = sz_list_zip_with_index(xs);
    assert(sz_list_len(zix) == 2);
    pair = (SzPair *)sz_list_head(zix);
    assert(sz_unbox_i64(pair->left) == 0);
    assert(pair->right == a);
    pair = (SzPair *)sz_list_at(zix, 1);
    assert(sz_unbox_i64(pair->left) == 1);
    assert(pair->right == b);
    sz_list_free(zix);
    zix = sz_list_zip_with_index(NULL);
    assert(sz_list_is_empty(zix));
    n1 = sz_box_i64(1);
    n2 = sz_box_i64(2);
    n3 = sz_box_i64(3);
    ns = sz_list_cons(n1, NULL);
    tmp = sz_list_append(ns, n2);
    sz_release(ns);
    ns = sz_list_append(tmp, n3);
    sz_release(tmp);
    z0 = sz_box_i64(0);
    sum = sz_list_fold_left(ns, z0, fold_add_i64, NULL);
    assert(sz_unbox_i64(sum) == 6);
    sz_release(sum);
    sum = sz_list_fold_left(NULL, z0, fold_add_i64, NULL);
    assert(sz_unbox_i64(sum) == 0);
    sz_release(sum);
    sum = sz_list_fold_right(ns, z0, fold_add_i64, NULL);
    assert(sz_unbox_i64(sum) == 6);
    sz_release(sum);
    folded = (SzString *)sz_list_fold_left(xs, bang, fold_concat_pair, NULL);
    assert(strcmp(sz_string_cstr(folded), "!ab") == 0);
    sz_release(folded);
    folded = (SzString *)sz_list_fold_right(xs, bang, fold_concat_pair, NULL);
    assert(strcmp(sz_string_cstr(folded), "ab!") == 0);
    sz_release(folded);
    folded = (SzString *)sz_list_fold_left(NULL, bang, fold_concat_pair, NULL);
    assert(strcmp(sz_string_cstr(folded), "!") == 0);
    sz_release(folded);
    /* Timeline.fold visits every state index in order. A null timeline
     * returns the seed. */
    {
      const char *tlp = "/tmp/scuzz_test_io_tl_fold.dump";
      void *tl;
      write_text(tlp, "# timeline v=3 n=3\n--- 0\nlast_hit:\n\ndrive:\n\nsignals:\n[]\na11y:\n"
                      "--- 1\nlast_hit:\n\ndrive:\n\nsignals:\n[]\na11y:\n"
                      "--- 2\nlast_hit:\n\ndrive:\n\nsignals:\n[]\na11y:\n");
      tl = sz_timeline_load(tlp);
      assert(tl);
      sum = sz_timeline_fold(tl, z0, fold_add_i64, NULL);
      assert(sz_unbox_i64(sum) == 3);
      sz_release(sum);
      sum = sz_timeline_fold(NULL, n1, fold_add_i64, NULL);
      assert(sz_unbox_i64(sum) == 1);
      sz_release(sum);
      sz_timeline_free(tl);
      remove(tlp);
    }
    sz_list_free(ns);
    sz_list_free(xs);
    sz_release(n1);
    sz_release(n2);
    sz_release(n3);
    sz_release(z0);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(bang);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* List.scanLeft / scanRight / reduceLeft / reduceRight. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *a;
    SzString *b;
    SzString *bang;
    SzList *xs;
    SzList *tmp;
    SzList *scanned;
    void *n1;
    void *n2;
    void *n3;
    void *z0;
    void *sum;
    SzList *ns;
    SzString *folded;
    sz_alloc_stats(&base_bytes, &base_count);
    a = sz_string_from_cstr("a");
    b = sz_string_from_cstr("b");
    bang = sz_string_from_cstr("!");
    xs = sz_list_cons(a, NULL);
    tmp = sz_list_append(xs, b);
    sz_release(xs);
    xs = tmp;
    n1 = sz_box_i64(1);
    n2 = sz_box_i64(2);
    n3 = sz_box_i64(3);
    ns = sz_list_cons(n1, NULL);
    tmp = sz_list_append(ns, n2);
    sz_release(ns);
    ns = sz_list_append(tmp, n3);
    sz_release(tmp);
    z0 = sz_box_i64(0);
    scanned = sz_list_scan_left(ns, z0, fold_add_i64, NULL);
    assert(sz_list_len(scanned) == 4);
    assert(sz_unbox_i64(sz_list_at(scanned, 0)) == 0);
    assert(sz_unbox_i64(sz_list_at(scanned, 1)) == 1);
    assert(sz_unbox_i64(sz_list_at(scanned, 2)) == 3);
    assert(sz_unbox_i64(sz_list_at(scanned, 3)) == 6);
    sz_list_free(scanned);
    scanned = sz_list_scan_right(ns, z0, fold_add_i64, NULL);
    assert(sz_list_len(scanned) == 4);
    assert(sz_unbox_i64(sz_list_at(scanned, 0)) == 6);
    assert(sz_unbox_i64(sz_list_at(scanned, 1)) == 5);
    assert(sz_unbox_i64(sz_list_at(scanned, 2)) == 3);
    assert(sz_unbox_i64(sz_list_at(scanned, 3)) == 0);
    sz_list_free(scanned);
    scanned = sz_list_scan_left(NULL, z0, fold_add_i64, NULL);
    assert(sz_list_len(scanned) == 1);
    assert(sz_unbox_i64(sz_list_head(scanned)) == 0);
    sz_list_free(scanned);
    scanned = sz_list_scan_right(NULL, z0, fold_add_i64, NULL);
    assert(sz_list_len(scanned) == 1);
    assert(sz_unbox_i64(sz_list_head(scanned)) == 0);
    sz_list_free(scanned);
    scanned = sz_list_scan_left(xs, bang, fold_concat_pair, NULL);
    assert(sz_list_len(scanned) == 3);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_at(scanned, 0)), "!") == 0);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_at(scanned, 1)), "!a") == 0);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_at(scanned, 2)), "!ab") == 0);
    sz_list_free(scanned);
    scanned = sz_list_scan_right(xs, bang, fold_concat_pair, NULL);
    assert(sz_list_len(scanned) == 3);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_at(scanned, 0)), "ab!") == 0);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_at(scanned, 1)), "b!") == 0);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_at(scanned, 2)), "!") == 0);
    sz_list_free(scanned);
    sum = sz_list_reduce_left(ns, fold_add_i64, NULL);
    assert(sz_unbox_i64(sum) == 6);
    sz_release(sum);
    sum = sz_list_reduce_right(ns, fold_add_i64, NULL);
    assert(sz_unbox_i64(sum) == 6);
    sz_release(sum);
    folded = (SzString *)sz_list_reduce_left(xs, fold_concat_pair, NULL);
    assert(strcmp(sz_string_cstr(folded), "ab") == 0);
    sz_release(folded);
    folded = (SzString *)sz_list_reduce_right(xs, fold_concat_pair, NULL);
    assert(strcmp(sz_string_cstr(folded), "ab") == 0);
    sz_release(folded);
    tmp = sz_list_cons(a, NULL);
    folded = (SzString *)sz_list_reduce_left(tmp, fold_concat_pair, NULL);
    assert(strcmp(sz_string_cstr(folded), "a") == 0);
    sz_release(folded);
    sz_list_free(tmp);
    sz_list_free(ns);
    sz_list_free(xs);
    sz_release(n1);
    sz_release(n2);
    sz_release(n3);
    sz_release(z0);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(bang);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *a;
    SzString *a2;
    SzString *b;
    SzString *c;
    SzString *z;
    SzList *xs;
    SzList *tmp;
    SzList *ys;
    SzList *out;
    void *n1;
    void *n2;
    void *n9;
    SzList *ns;
    sz_alloc_stats(&base_bytes, &base_count);
    a = sz_string_from_cstr("a");
    a2 = sz_string_from_cstr("a");
    b = sz_string_from_cstr("b");
    c = sz_string_from_cstr("c");
    z = sz_string_from_cstr("z");
    xs = sz_list_cons(a, NULL);
    tmp = sz_list_append(xs, b);
    sz_release(xs);
    xs = sz_list_append(tmp, a);
    sz_release(tmp);
    tmp = sz_list_append(xs, c);
    sz_release(xs);
    xs = tmp;
    assert(sz_ptr_eq(a, a2) == 1);
    assert(sz_ptr_eq(a, b) == 0);
    assert(sz_ptr_eq(NULL, NULL) == 1);
    assert(sz_ptr_eq(a, NULL) == 0);
    assert(sz_list_contains(xs, a2) == 1);
    assert(sz_list_contains(xs, z) == 0);
    assert(sz_list_contains(NULL, a) == 0);
    assert(sz_list_index_of(xs, a2) == 0);
    assert(sz_list_index_of(xs, b) == 1);
    assert(sz_list_index_of(xs, z) == -1);
    assert(sz_list_index_of(NULL, a) == -1);
    assert(sz_list_last_index_of(xs, a2) == 2);
    assert(sz_list_last_index_of(xs, b) == 1);
    assert(sz_list_last_index_of(xs, z) == -1);
    out = sz_list_distinct(xs);
    assert(sz_list_len(out) == 3);
    assert(out->head == a);
    assert(sz_list_at(out, 1) == b);
    assert(sz_list_at(out, 2) == c);
    sz_list_free(out);
    out = sz_list_distinct(NULL);
    assert(sz_list_is_empty(out));
    ys = sz_list_cons(a2, NULL);
    tmp = sz_list_append(ys, z);
    sz_release(ys);
    ys = tmp;
    out = sz_list_diff(xs, ys);
    assert(sz_list_len(out) == 2);
    assert(out->head == b);
    assert(sz_list_at(out, 1) == c);
    sz_list_free(out);
    out = sz_list_diff(xs, NULL);
    assert(sz_list_len(out) == 4);
    assert(out->head == a);
    sz_list_free(out);
    out = sz_list_diff(NULL, ys);
    assert(sz_list_is_empty(out));
    out = sz_list_intersect(xs, ys);
    assert(sz_list_len(out) == 2);
    assert(out->head == a);
    assert(sz_list_at(out, 1) == a);
    sz_list_free(out);
    out = sz_list_intersect(xs, NULL);
    assert(sz_list_is_empty(out));
    out = sz_list_intersect(NULL, ys);
    assert(sz_list_is_empty(out));
    n1 = sz_box_i64(1);
    n2 = sz_box_i64(2);
    n9 = sz_box_i64(1);
    ns = sz_list_cons(n1, NULL);
    tmp = sz_list_append(ns, n2);
    sz_release(ns);
    ns = sz_list_append(tmp, n1);
    sz_release(tmp);
    assert(sz_ptr_eq(n1, n9) == 1);
    assert(sz_list_contains(ns, n9) == 1);
    assert(sz_list_index_of(ns, n9) == 0);
    assert(sz_list_last_index_of(ns, n9) == 2);
    out = sz_list_distinct(ns);
    assert(sz_list_len(out) == 2);
    assert(sz_unbox_i64(sz_list_head(out)) == 1);
    assert(sz_unbox_i64(sz_list_at(out, 1)) == 2);
    sz_list_free(out);
    sz_list_free(ns);
    sz_release(n1);
    sz_release(n2);
    sz_release(n9);
    sz_list_free(xs);
    sz_list_free(ys);
    sz_string_free(a);
    sz_string_free(a2);
    sz_string_free(b);
    sz_string_free(c);
    sz_string_free(z);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* List.startsWith / endsWith / sameElements / patch / findLast / prefixLength. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *a;
    SzString *a2;
    SzString *b;
    SzString *c;
    SzString *x;
    SzString *y;
    SzList *xs;
    SzList *tmp;
    SzList *pre;
    SzList *suf;
    SzList *other;
    SzList *out;
    void *n1;
    void *n2;
    void *n3;
    SzList *ns;
    sz_alloc_stats(&base_bytes, &base_count);
    a = sz_string_from_cstr("a");
    a2 = sz_string_from_cstr("a");
    b = sz_string_from_cstr("b");
    c = sz_string_from_cstr("c");
    x = sz_string_from_cstr("x");
    y = sz_string_from_cstr("y");
    xs = sz_list_cons(a, NULL);
    tmp = sz_list_append(xs, b);
    sz_release(xs);
    xs = sz_list_append(tmp, a);
    sz_release(tmp);
    tmp = sz_list_append(xs, c);
    sz_release(xs);
    xs = tmp;
    pre = sz_list_cons(a2, NULL);
    tmp = sz_list_append(pre, b);
    sz_release(pre);
    pre = tmp;
    suf = sz_list_cons(a2, NULL);
    tmp = sz_list_append(suf, c);
    sz_release(suf);
    suf = tmp;
    assert(sz_list_starts_with(xs, pre) == 1);
    assert(sz_list_starts_with(xs, suf) == 0);
    assert(sz_list_starts_with(xs, NULL) == 1);
    assert(sz_list_starts_with(NULL, NULL) == 1);
    assert(sz_list_starts_with(NULL, pre) == 0);
    assert(sz_list_ends_with(xs, suf) == 1);
    assert(sz_list_ends_with(xs, pre) == 0);
    assert(sz_list_ends_with(xs, NULL) == 1);
    assert(sz_list_ends_with(NULL, NULL) == 1);
    assert(sz_list_ends_with(NULL, suf) == 0);
    assert(sz_list_same_elements(xs, xs) == 1);
    assert(sz_list_same_elements(xs, pre) == 0);
    assert(sz_list_same_elements(NULL, NULL) == 1);
    assert(sz_list_same_elements(xs, NULL) == 0);
    other = sz_list_cons(x, NULL);
    tmp = sz_list_append(other, y);
    sz_release(other);
    other = tmp;
    out = sz_list_patch(xs, 1, other, 2);
    assert(sz_list_len(out) == 4);
    assert(out->head == a);
    assert(sz_list_at(out, 1) == x);
    assert(sz_list_at(out, 2) == y);
    assert(sz_list_at(out, 3) == c);
    sz_list_free(out);
    out = sz_list_patch(xs, 0, other, 0);
    assert(sz_list_len(out) == 6);
    assert(out->head == x);
    assert(sz_list_at(out, 2) == a);
    sz_list_free(out);
    out = sz_list_patch(xs, 10, other, 2);
    assert(sz_list_len(out) == 6);
    assert(sz_list_at(out, 4) == x);
    sz_list_free(out);
    out = sz_list_patch(NULL, 0, other, 1);
    assert(sz_list_len(out) == 2);
    assert(out->head == x);
    sz_list_free(out);
    out = sz_list_patch(xs, -1, other, -3);
    assert(sz_list_len(out) == 6);
    assert(out->head == x);
    sz_list_free(out);
    out = sz_list_find_last(xs, keep_a, NULL);
    assert(sz_list_len(out) == 1);
    assert(out->head == a);
    sz_list_free(out);
    out = sz_list_find_last(xs, keep_none, NULL);
    assert(sz_list_is_empty(out));
    out = sz_list_find_last(NULL, keep_a, NULL);
    assert(sz_list_is_empty(out));
    assert(sz_list_prefix_length(xs, keep_a, NULL) == 1);
    assert(sz_list_prefix_length(xs, keep_none, NULL) == 0);
    assert(sz_list_prefix_length(NULL, keep_a, NULL) == 0);
    n1 = sz_box_i64(1);
    n2 = sz_box_i64(2);
    n3 = sz_box_i64(1);
    ns = sz_list_cons(n1, NULL);
    tmp = sz_list_append(ns, n2);
    sz_release(ns);
    ns = sz_list_append(tmp, n1);
    sz_release(tmp);
    tmp = sz_list_cons(n3, NULL);
    assert(sz_list_starts_with(ns, tmp) == 1);
    sz_list_free(tmp);
    tmp = sz_list_cons(n2, NULL);
    assert(sz_list_ends_with(ns, tmp) == 0);
    sz_list_free(tmp);
    sz_list_free(ns);
    sz_release(n1);
    sz_release(n2);
    sz_release(n3);
    sz_list_free(xs);
    sz_list_free(pre);
    sz_list_free(suf);
    sz_list_free(other);
    sz_string_free(a);
    sz_string_free(a2);
    sz_string_free(b);
    sz_string_free(c);
    sz_string_free(x);
    sz_string_free(y);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* List.indexOfSlice / lastIndexOfSlice / segmentLength / isDefinedAt /
   * lengthCompare. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *a;
    SzString *a2;
    SzString *b;
    SzString *c;
    SzList *xs;
    SzList *tmp;
    SzList *ab;
    SzList *ba;
    SzList *aa;
    void *n1;
    void *n2;
    void *n9;
    SzList *ns;
    SzList *nslice;
    sz_alloc_stats(&base_bytes, &base_count);
    a = sz_string_from_cstr("a");
    a2 = sz_string_from_cstr("a");
    b = sz_string_from_cstr("b");
    c = sz_string_from_cstr("c");
    xs = sz_list_cons(a, NULL);
    tmp = sz_list_append(xs, b);
    sz_release(xs);
    xs = sz_list_append(tmp, a);
    sz_release(tmp);
    tmp = sz_list_append(xs, b);
    sz_release(xs);
    xs = tmp;
    ab = sz_list_cons(a2, NULL);
    tmp = sz_list_append(ab, b);
    sz_release(ab);
    ab = tmp;
    ba = sz_list_cons(b, NULL);
    tmp = sz_list_append(ba, a2);
    sz_release(ba);
    ba = tmp;
    aa = sz_list_cons(a2, NULL);
    tmp = sz_list_append(aa, a2);
    sz_release(aa);
    aa = tmp;
    assert(sz_list_index_of_slice(xs, ab) == 0);
    assert(sz_list_last_index_of_slice(xs, ab) == 2);
    assert(sz_list_index_of_slice(xs, ba) == 1);
    assert(sz_list_last_index_of_slice(xs, ba) == 1);
    assert(sz_list_index_of_slice(xs, aa) == -1);
    assert(sz_list_last_index_of_slice(xs, aa) == -1);
    assert(sz_list_index_of_slice(xs, NULL) == 0);
    assert(sz_list_last_index_of_slice(xs, NULL) == 4);
    assert(sz_list_index_of_slice(NULL, NULL) == 0);
    assert(sz_list_last_index_of_slice(NULL, NULL) == 0);
    assert(sz_list_index_of_slice(NULL, ab) == -1);
    assert(sz_list_last_index_of_slice(NULL, ab) == -1);
    tmp = sz_list_cons(a, NULL);
    {
      SzList *mid = sz_list_append(tmp, b);
      sz_release(tmp);
      tmp = sz_list_append(mid, c);
      sz_release(mid);
    }
    assert(sz_list_index_of_slice(xs, tmp) == -1);
    sz_list_free(tmp);
    assert(sz_list_segment_length(xs, keep_a, NULL, 0) == 1);
    assert(sz_list_segment_length(xs, keep_a, NULL, 2) == 1);
    assert(sz_list_segment_length(xs, keep_a, NULL, 1) == 0);
    assert(sz_list_segment_length(xs, keep_a, NULL, -3) == 1);
    assert(sz_list_segment_length(xs, keep_a, NULL, 9) == 0);
    assert(sz_list_segment_length(NULL, keep_a, NULL, 0) == 0);
    assert(sz_list_is_defined_at(xs, 0) == 1);
    assert(sz_list_is_defined_at(xs, 3) == 1);
    assert(sz_list_is_defined_at(xs, 4) == 0);
    assert(sz_list_is_defined_at(xs, -1) == 0);
    assert(sz_list_is_defined_at(NULL, 0) == 0);
    assert(sz_list_length_compare(xs, 4) == 0);
    assert(sz_list_length_compare(xs, 3) > 0);
    assert(sz_list_length_compare(xs, 5) < 0);
    assert(sz_list_length_compare(NULL, 0) == 0);
    assert(sz_list_length_compare(NULL, 1) < 0);
    assert(sz_list_length_compare(xs, -1) > 0);
    n1 = sz_box_i64(1);
    n2 = sz_box_i64(2);
    n9 = sz_box_i64(1);
    ns = sz_list_cons(n1, NULL);
    tmp = sz_list_append(ns, n2);
    sz_release(ns);
    ns = sz_list_append(tmp, n1);
    sz_release(tmp);
    nslice = sz_list_cons(n9, NULL);
    tmp = sz_list_append(nslice, n2);
    sz_release(nslice);
    nslice = tmp;
    assert(sz_list_index_of_slice(ns, nslice) == 0);
    assert(sz_list_last_index_of_slice(ns, nslice) == 0);
    assert(sz_list_is_defined_at(ns, 2) == 1);
    assert(sz_list_length_compare(ns, 3) == 0);
    sz_list_free(nslice);
    sz_list_free(ns);
    sz_release(n1);
    sz_release(n2);
    sz_release(n9);
    sz_list_free(xs);
    sz_list_free(ab);
    sz_list_free(ba);
    sz_list_free(aa);
    sz_string_free(a);
    sz_string_free(a2);
    sz_string_free(b);
    sz_string_free(c);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* List.sort / sortBy / max / min / maxBy / minBy. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *a;
    SzString *b;
    SzString *c;
    SzString *aa;
    SzList *xs;
    SzList *out;
    SzList *ns;
    void *n1;
    void *n2;
    void *n3;
    sz_alloc_stats(&base_bytes, &base_count);
    a = sz_string_from_cstr("c");
    b = sz_string_from_cstr("a");
    c = sz_string_from_cstr("b");
    aa = sz_string_from_cstr("aa");
    xs = sz_list_cons(a, NULL);
    {
      SzList *tmp = sz_list_append(xs, b);
      sz_release(xs);
      xs = sz_list_append(tmp, c);
      sz_release(tmp);
    }
    out = sz_list_sort(xs);
    assert(sz_list_len(out) == 3);
    assert(out->head == b);
    assert(sz_list_at(out, 1) == c);
    assert(sz_list_at(out, 2) == a);
    sz_list_free(out);
    out = sz_list_sort(NULL);
    assert(sz_list_is_empty(out));
    assert(sz_list_max(xs) == a);
    assert(sz_list_min(xs) == b);
    sz_list_free(xs);
    xs = sz_list_cons(aa, NULL);
    {
      SzList *tmp = sz_list_append(xs, b);
      sz_release(xs);
      xs = sz_list_append(tmp, a);
      sz_release(tmp);
    }
    out = sz_list_sort_by(xs, str_len_key, NULL);
    assert(sz_list_len(out) == 3);
    assert(out->head == b);
    assert(sz_list_at(out, 1) == a);
    assert(sz_list_at(out, 2) == aa);
    sz_list_free(out);
    assert(sz_list_max_by(xs, str_len_key, NULL, 1) == aa);
    assert(sz_list_max_by(xs, str_len_key, NULL, 0) == b);
    sz_list_free(xs);
    n1 = sz_box_i64(3);
    n2 = sz_box_i64(1);
    n3 = sz_box_i64(2);
    ns = sz_list_cons(n1, NULL);
    {
      SzList *tmp = sz_list_append(ns, n2);
      sz_release(ns);
      ns = sz_list_append(tmp, n3);
      sz_release(tmp);
    }
    out = sz_list_sort(ns);
    assert(sz_unbox_i64(sz_list_head(out)) == 1);
    assert(sz_unbox_i64(sz_list_at(out, 1)) == 2);
    assert(sz_unbox_i64(sz_list_at(out, 2)) == 3);
    sz_list_free(out);
    assert(sz_unbox_i64(sz_list_max(ns)) == 3);
    assert(sz_unbox_i64(sz_list_min(ns)) == 1);
    sz_list_free(ns);
    sz_release(n1);
    sz_release(n2);
    sz_release(n3);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
    sz_string_free(aa);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    void *low;
    void *mid;
    void *high;
    void *nan;
    SzList *xs;
    SzList *out;
    sz_alloc_stats(&base_bytes, &base_count);
    low = test_fbox(-1.0);
    mid = test_fbox(0.0);
    high = test_fbox(2.0);
    nan = test_fbox(NAN);
    xs = sz_list_cons(low, NULL);
    out = sz_list_append(xs, nan);
    sz_release(xs);
    xs = sz_list_append(out, high);
    sz_release(out);
    out = sz_list_append(xs, mid);
    sz_release(xs);
    xs = out;
    out = sz_list_sort_float(xs);
    assert(sz_list_at(out, 0) == low);
    assert(sz_list_at(out, 1) == mid);
    assert(sz_list_at(out, 2) == high);
    assert(sz_list_at(out, 3) == nan);
    assert(sz_list_max_float(xs) == nan);
    assert(sz_list_min_float(xs) == low);
    sz_release(out);
    sz_release(xs);
    sz_release(low);
    sz_release(mid);
    sz_release(high);
    sz_release(nan);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* List.groupBy / sum / product. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *aa;
    SzString *b;
    SzString *cc;
    SzString *ab;
    SzString *ac;
    SzList *xs;
    SzList *ns;
    SzMap *g;
    SzList *keys;
    SzList *vals;
    SzList *row;
    void *n1;
    void *n2;
    void *n3;
    sz_alloc_stats(&base_bytes, &base_count);
    aa = sz_string_from_cstr("aa");
    b = sz_string_from_cstr("b");
    cc = sz_string_from_cstr("cc");
    xs = sz_list_cons(aa, NULL);
    {
      SzList *tmp = sz_list_append(xs, b);
      sz_release(xs);
      xs = sz_list_append(tmp, cc);
      sz_release(tmp);
    }
    g = sz_list_group_by(xs, str_len_key, NULL, 0);
    assert(sz_map_size(g) == 2);
    keys = sz_map_keys(g);
    assert(sz_list_len(keys) == 2);
    assert(sz_unbox_i64(sz_list_head(keys)) == 1);
    assert(sz_unbox_i64(sz_list_at(keys, 1)) == 2);
    vals = sz_map_values(g);
    row = (SzList *)sz_list_head(vals);
    assert(sz_list_len(row) == 1);
    assert(row->head == b);
    row = (SzList *)sz_list_at(vals, 1);
    assert(sz_list_len(row) == 2);
    assert(row->head == aa);
    assert(sz_list_at(row, 1) == cc);
    sz_list_free(keys);
    sz_list_free(vals);
    sz_release(g);
    g = sz_list_group_by(NULL, str_len_key, NULL, 0);
    assert(g == NULL);
    sz_list_free(xs);
    ab = sz_string_from_cstr("ab");
    ac = sz_string_from_cstr("ac");
    xs = sz_list_cons(ab, NULL);
    {
      SzList *tmp = sz_list_append(xs, ac);
      sz_release(xs);
      xs = sz_list_append(tmp, b);
      sz_release(tmp);
    }
    g = sz_list_group_by(xs, str_take1, NULL, 1);
    assert(sz_map_size(g) == 2);
    keys = sz_map_keys(g);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(keys)), "a") == 0);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_at(keys, 1)), "b") == 0);
    vals = sz_map_values(g);
    row = (SzList *)sz_list_head(vals);
    assert(sz_list_len(row) == 2);
    assert(row->head == ab);
    assert(sz_list_at(row, 1) == ac);
    row = (SzList *)sz_list_at(vals, 1);
    assert(sz_list_len(row) == 1);
    assert(row->head == b);
    sz_list_free(keys);
    sz_list_free(vals);
    sz_release(g);
    sz_list_free(xs);
    n1 = sz_box_i64(3);
    n2 = sz_box_i64(1);
    n3 = sz_box_i64(3);
    ns = sz_list_cons(n1, NULL);
    {
      SzList *tmp = sz_list_append(ns, n2);
      sz_release(ns);
      ns = sz_list_append(tmp, n3);
      sz_release(tmp);
    }
    g = sz_list_group_by(ns, map_id, NULL, 0);
    assert(sz_map_size(g) == 2);
    keys = sz_map_keys(g);
    assert(sz_unbox_i64(sz_list_head(keys)) == 1);
    assert(sz_unbox_i64(sz_list_at(keys, 1)) == 3);
    vals = sz_map_values(g);
    row = (SzList *)sz_list_at(vals, 1);
    assert(sz_list_len(row) == 2);
    sz_list_free(keys);
    sz_list_free(vals);
    sz_release(g);
    assert(sz_list_sum(ns) == 7);
    assert(sz_list_product(ns) == 9);
    assert(sz_list_sum(NULL) == 0);
    assert(sz_list_product(NULL) == 1);
    sz_list_free(ns);
    sz_release(n1);
    sz_release(n2);
    sz_release(n3);
    sz_string_free(aa);
    sz_string_free(b);
    sz_string_free(cc);
    sz_string_free(ab);
    sz_string_free(ac);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* List.distinctBy / toMap / toSet / Map.toList. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *aa;
    SzString *b;
    SzString *cc;
    SzString *d;
    SzString *ka;
    SzString *kb;
    SzString *va;
    SzString *vb;
    SzString *v9;
    SzList *xs;
    SzList *tmp;
    SzList *out;
    SzPair *p1;
    SzPair *p2;
    SzPair *p3;
    SzList *pairs;
    SzMap *m;
    SzMap *s;
    SzList *keys;
    SzList *rows;
    SzPair *row;
    void *n1;
    void *n2;
    void *n3;
    SzList *ns;
    sz_alloc_stats(&base_bytes, &base_count);
    aa = sz_string_from_cstr("aa");
    b = sz_string_from_cstr("b");
    cc = sz_string_from_cstr("cc");
    d = sz_string_from_cstr("d");
    xs = sz_list_cons(aa, NULL);
    tmp = sz_list_append(xs, b);
    sz_release(xs);
    xs = sz_list_append(tmp, cc);
    sz_release(tmp);
    tmp = sz_list_append(xs, d);
    sz_release(xs);
    xs = tmp;
    out = sz_list_distinct_by(xs, str_len_key, NULL, 0);
    assert(sz_list_len(out) == 2);
    assert(out->head == aa);
    assert(sz_list_at(out, 1) == b);
    sz_list_free(out);
    out = sz_list_distinct_by(NULL, str_len_key, NULL, 0);
    assert(out == NULL);
    sz_list_free(xs);
    ka = sz_string_from_cstr("a");
    kb = sz_string_from_cstr("b");
    va = sz_string_from_cstr("1");
    vb = sz_string_from_cstr("2");
    v9 = sz_string_from_cstr("9");
    p1 = sz_pair_new(ka, va);
    p2 = sz_pair_new(kb, vb);
    p3 = sz_pair_new(ka, v9);
    pairs = sz_list_cons(p1, NULL);
    tmp = sz_list_append(pairs, p2);
    sz_release(pairs);
    pairs = sz_list_append(tmp, p3);
    sz_release(tmp);
    m = sz_list_to_map(pairs);
    assert(sz_map_size(m) == 2);
    assert(strcmp(sz_string_cstr((SzString *)sz_map_get_or(m, ka, NULL)), "9") ==
           0);
    assert(strcmp(sz_string_cstr((SzString *)sz_map_get_or(m, kb, NULL)), "2") ==
           0);
    rows = sz_map_to_list(m);
    assert(sz_list_len(rows) == 2);
    row = (SzPair *)sz_list_head(rows);
    assert(row->left == ka);
    assert(strcmp(sz_string_cstr((SzString *)row->right), "9") == 0);
    sz_list_free(rows);
    sz_release(m);
    m = sz_list_to_map(NULL);
    assert(m == NULL);
    rows = sz_map_to_list(NULL);
    assert(rows == NULL);
    sz_list_free(pairs);
    sz_release(p1);
    sz_release(p2);
    sz_release(p3);
    xs = sz_list_cons(kb, NULL);
    tmp = sz_list_append(xs, ka);
    sz_release(xs);
    xs = sz_list_append(tmp, kb);
    sz_release(tmp);
    s = sz_list_to_set(xs, 1);
    assert(sz_map_size(s) == 2);
    keys = sz_map_keys(s);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(keys)), "a") == 0);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_at(keys, 1)), "b") == 0);
    sz_list_free(keys);
    sz_release(s);
    s = sz_list_to_set(NULL, 1);
    assert(s == NULL);
    sz_list_free(xs);
    n1 = sz_box_i64(1);
    n2 = sz_box_i64(2);
    n3 = sz_box_i64(1);
    ns = sz_list_cons(n1, NULL);
    tmp = sz_list_append(ns, n2);
    sz_release(ns);
    ns = sz_list_append(tmp, n3);
    sz_release(tmp);
    s = sz_list_to_set(ns, 0);
    assert(sz_map_size(s) == 2);
    keys = sz_map_keys(s);
    assert(sz_unbox_i64(sz_list_head(keys)) == 1);
    assert(sz_unbox_i64(sz_list_at(keys, 1)) == 2);
    sz_list_free(keys);
    sz_release(s);
    sz_list_free(ns);
    sz_release(n1);
    sz_release(n2);
    sz_release(n3);
    sz_string_free(aa);
    sz_string_free(b);
    sz_string_free(cc);
    sz_string_free(d);
    sz_string_free(ka);
    sz_string_free(kb);
    sz_string_free(va);
    sz_string_free(vb);
    sz_string_free(v9);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* List.concat: left spine copy; empty left retains right. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("c");
    SzList *xs = sz_list_cons(a, sz_list_nil());
    SzList *ys = sz_list_cons(b, sz_list_cons(c, sz_list_nil()));
    SzList *zs = sz_list_concat(xs, ys);
    SzList *empty;
    assert(sz_list_len(zs) == 3);
    assert(zs->head == a);
    assert(zs->tail && zs->tail->head == b);
    assert(zs->tail->tail && zs->tail->tail->head == c);
    assert(sz_list_len(xs) == 1);
    sz_list_free(zs);
    empty = sz_list_concat(NULL, ys);
    assert(empty == ys);
    sz_release(empty);
    empty = sz_list_concat(xs, NULL);
    assert(sz_list_len(empty) == 1);
    assert(empty->head == a);
    sz_list_free(empty);
    sz_list_free(xs);
    sz_list_free(ys);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
  }

  /* List.concat take: a unique spine links the right list. A shared spine copies. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *a;
    SzString *b;
    SzString *c;
    SzList *xs;
    SzList *ys;
    SzList *inner;
    SzList *zs;
    SzList *tail;
    sz_alloc_stats(&base_bytes, &base_count);
    a = sz_string_from_cstr("a");
    b = sz_string_from_cstr("b");
    c = sz_string_from_cstr("c");
    inner = sz_list_cons(c, NULL);
    ys = sz_list_cons(b, inner);
    sz_release(inner);
    xs = sz_list_cons(a, NULL);
    zs = sz_list_concat_take(xs, ys);
    assert(zs == xs);
    assert(sz_list_len(zs) == 3);
    assert(zs->head == a);
    assert(zs->tail == ys);
    assert(zs->tail->head == b);
    sz_list_free(zs);
    sz_release(ys);
    ys = sz_list_cons(b, NULL);
    zs = sz_list_concat_take(NULL, ys);
    assert(zs == ys);
    sz_release(zs);
    xs = sz_list_cons(a, NULL);
    sz_retain(xs);
    zs = sz_list_concat_take(xs, ys);
    assert(zs != xs);
    assert(sz_list_len(xs) == 1);
    assert(xs->head == a);
    assert(sz_list_len(zs) == 2);
    assert(zs->tail == ys);
    sz_list_free(zs);
    sz_release(xs);
    inner = sz_list_cons(b, NULL);
    xs = sz_list_cons(a, inner);
    sz_release(inner);
    tail = sz_list_tail(xs);
    zs = sz_list_concat_take(xs, tail);
    assert(sz_list_len(zs) == 3);
    assert(zs != tail);
    sz_list_free(zs);
    sz_release(ys);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* A source pointer reuses its pinned literal. Equal text stays interned. */
  {
    static const char first[] = "scuzz-lit-cache";
    static const char second[] = "scuzz-lit-cache";
    SzString *lit;
    assert((const void *)first != (const void *)second);
    lit = sz_string_lit(first);
    assert(lit == sz_string_lit(first));
    assert(lit == sz_string_lit(second));
  }

  /* Reuse one source address after a code unload. Keep old text intact. */
  {
    static char source[] = "old";
    static const char old_copy[] = "old";
    SzString *old = sz_string_lit(source);
    SzString *next;
    sz_string_lit_cache_clear();
    memcpy(source, "new", sizeof source);
    next = sz_string_lit(source);
    assert(next != old);
    assert(strcmp(sz_string_cstr(old), "old") == 0);
    assert(strcmp(sz_string_cstr(next), "new") == 0);
    assert(old == sz_string_lit(old_copy));
  }

  /* Str.concat take: a unique left grows. A pinned left stays intact. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *a;
    SzString *b;
    SzString *lit;
    SzString *out;
    lit = sz_string_lit("ab");
    sz_alloc_stats(&base_bytes, &base_count);
    a = sz_string_from_cstr("a");
    b = sz_string_from_cstr("b");
    out = sz_string_concat_take(a, b);
    assert(out == a);
    assert(strcmp(sz_string_cstr(out), "ab") == 0);
    out = sz_string_concat_take(out, b);
    assert(strcmp(sz_string_cstr(out), "abb") == 0);
    out = sz_string_concat_take(out, out);
    assert(strcmp(sz_string_cstr(out), "abbabb") == 0);
    sz_release(out);
    out = sz_string_concat_take(NULL, b);
    assert(strcmp(sz_string_cstr(out), "b") == 0);
    sz_release(out);
    a = sz_string_from_cstr("aa");
    sz_retain(a);
    out = sz_string_concat_take(a, b);
    assert(out != a);
    assert(strcmp(sz_string_cstr(a), "aa") == 0);
    assert(strcmp(sz_string_cstr(out), "aab") == 0);
    assert(sz_rc_count(a) == 1);
    sz_release(a);
    sz_release(out);
    out = sz_string_concat_take(lit, b);
    assert(out != lit);
    assert(strcmp(sz_string_cstr(lit), "ab") == 0);
    assert(strcmp(sz_string_cstr(out), "abb") == 0);
    sz_release(out);
    sz_release(b);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Spine combinators loop: 10k cells finish and do not leak. One shared
   * string is the head of every cons. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *s;
    SzString *y;
    SzList *xs = NULL;
    SzList *tmp;
    SzList *ys;
    SzList *sing;
    SzList *nums = NULL;
    void *one;
    void *z0;
    void *sum;
    int i;
    sz_alloc_stats(&base_bytes, &base_count);
    s = sz_string_from_cstr("x");
    y = sz_string_from_cstr("y");
    for (i = 0; i < 10000; i++) {
      tmp = sz_list_cons(s, xs);
      sz_release(xs);
      xs = tmp;
    }
    ys = sz_list_map(xs, map_id, NULL);
    assert(sz_list_len(ys) == 10000);
    sz_list_free(ys);
    ys = sz_list_filter(xs, keep_not_b, NULL);
    assert(sz_list_len(ys) == 10000);
    sz_list_free(ys);
    ys = sz_list_concat(xs, NULL);
    assert(sz_list_len(ys) == 10000);
    sz_list_free(ys);
    ys = sz_list_init(xs);
    assert(sz_list_len(ys) == 9999);
    sz_list_free(ys);
    ys = sz_list_set_at(xs, 0, y);
    assert(sz_list_len(ys) == 10000);
    assert(ys->head == y);
    sz_list_free(ys);
    sing = sz_list_map(xs, map_singleton, NULL);
    ys = sz_list_flatten(sing);
    assert(sz_list_len(ys) == 10000);
    sz_list_free(ys);
    sz_list_free(sing);
    ys = sz_list_zip(xs, xs);
    assert(sz_list_len(ys) == 10000);
    sz_list_free(ys);
    ys = sz_list_tails(xs);
    assert(sz_list_len(ys) == 10001);
    sz_list_free(ys);
    ys = sz_list_takewhile(xs, keep_true, NULL);
    assert(sz_list_len(ys) == 10000);
    sz_list_free(ys);
    ys = sz_list_intersperse(xs, s);
    assert(sz_list_len(ys) == 19999);
    sz_list_free(ys);
    ys = sz_list_sliding(xs, 2);
    assert(sz_list_len(ys) == 9999);
    sz_list_free(ys);
    ys = sz_list_grouped(xs, 10);
    assert(sz_list_len(ys) == 1000);
    sz_list_free(ys);
    one = sz_box_i64(1);
    z0 = sz_box_i64(0);
    for (i = 0; i < 10000; i++) {
      tmp = sz_list_cons(one, nums);
      sz_release(nums);
      nums = tmp;
    }
    sum = sz_list_fold_right(nums, z0, fold_add_i64, NULL);
    assert(sz_unbox_i64(sum) == 10000);
    sz_release(sum);
    sz_list_free(nums);
    sz_release(one);
    sz_release(z0);
    sz_list_free(xs);
    sz_string_free(s);
    sz_string_free(y);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* 100k spine: init, takeWhile, and sliding must loop, not recurse. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *s;
    SzList *xs = NULL;
    SzList *tmp;
    SzList *ys;
    int i;
    sz_alloc_stats(&base_bytes, &base_count);
    s = sz_string_from_cstr("x");
    for (i = 0; i < 100000; i++) {
      tmp = sz_list_cons(s, xs);
      sz_release(xs);
      xs = tmp;
    }
    ys = sz_list_init(xs);
    assert(sz_list_len(ys) == 99999);
    sz_list_free(ys);
    ys = sz_list_takewhile(xs, keep_true, NULL);
    assert(sz_list_len(ys) == 100000);
    sz_list_free(ys);
    ys = sz_list_sliding(xs, 2);
    assert(sz_list_len(ys) == 99999);
    sz_list_free(ys);
    sz_list_free(xs);
    sz_string_free(s);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* List.flatten: concatenate inner lists. */
  {
    SzString *a = sz_string_from_cstr("a");
    SzString *b = sz_string_from_cstr("b");
    SzString *c = sz_string_from_cstr("c");
    SzList *inner1 = sz_list_cons(a, sz_list_nil());
    SzList *inner2 = sz_list_cons(b, sz_list_cons(c, sz_list_nil()));
    SzList *xss = sz_list_cons(inner1, sz_list_cons(inner2, sz_list_nil()));
    SzList *flat = sz_list_flatten(xss);
    SzList *empty;
    assert(sz_list_len(flat) == 3);
    assert(flat->head == a);
    assert(flat->tail && flat->tail->head == b);
    assert(flat->tail->tail && flat->tail->tail->head == c);
    sz_list_free(flat);
    empty = sz_list_flatten(NULL);
    assert(sz_list_is_empty(empty));
    sz_list_free(xss);
    sz_list_free(inner1);
    sz_list_free(inner2);
    sz_string_free(a);
    sz_string_free(b);
    sz_string_free(c);
  }
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *s;
    SzString *a;
    SzString *b;
    SzList *xs;
    SzList *ys;
    sz_alloc_stats(&base_bytes, &base_count);
    s = sz_string_from_cstr("rc");
    sz_retain(s);
    sz_release(s);
    sz_release(s);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
    a = sz_string_from_cstr("a");
    b = sz_string_from_cstr("b");
    xs = sz_list_cons(a, sz_list_nil());
    ys = sz_list_cons(b, xs);
    sz_list_free(ys);
    assert(xs->head == a);
    sz_list_free(xs);
    sz_string_free(a);
    sz_string_free(b);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Persistent map: shared subtrees; release returns to baseline. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *ka;
    SzString *kb;
    SzString *va;
    SzString *vb;
    SzMap *m0;
    SzMap *m1;
    SzMap *m2;
    sz_alloc_stats(&base_bytes, &base_count);
    ka = sz_string_from_cstr("a");
    kb = sz_string_from_cstr("b");
    va = sz_string_from_cstr("1");
    vb = sz_string_from_cstr("2");
    m0 = sz_map_empty();
    m1 = sz_map_set(m0, ka, va, 1);
    m2 = sz_map_set(m1, kb, vb, 1);
    assert(sz_map_contains(m2, ka) == 1);
    assert(sz_map_contains(m1, kb) == 0);
    assert(strcmp(sz_string_cstr((SzString *)sz_map_get_or(m2, ka, NULL)), "1") == 0);
    {
      SzAdt *hit = (SzAdt *)sz_map_get(m2, ka);
      SzAdt *miss = (SzAdt *)sz_map_get(m1, kb);
      SzString *kz = sz_string_from_cstr("z");
      SzAdt *absent = (SzAdt *)sz_map_get(m2, kz);
      assert(sz_adt_tag(hit) == 1);
      assert(strcmp(sz_string_cstr((SzString *)sz_adt_payload(hit)), "1") == 0);
      assert(sz_adt_tag(miss) == 0);
      assert(sz_adt_tag(absent) == 0);
      sz_release(hit);
      sz_release(miss);
      sz_release(absent);
      sz_string_free(kz);
    }
    {
      SzString *ke = sz_string_from_cstr("e");
      SzMap *empty = sz_map_set(NULL, ke, NULL, 1);
      SzAdt *some;
      SzString *kz = sz_string_from_cstr("z");
      SzAdt *none;
      assert(sz_map_contains(empty, ke) == 1);
      some = (SzAdt *)sz_map_get(empty, ke);
      none = (SzAdt *)sz_map_get(empty, kz);
      assert(sz_adt_tag(some) == 1);
      assert(sz_adt_payload(some) == NULL);
      assert(sz_adt_tag(none) == 0);
      sz_release(some);
      sz_release(none);
      sz_string_free(kz);
      sz_release(empty);
      sz_string_free(ke);
    }
    sz_release(m2);
    sz_release(m1);
    sz_string_free(ka);
    sz_string_free(kb);
    sz_string_free(va);
    sz_string_free(vb);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Persistent map remove / keys / size. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *ka;
    SzString *kb;
    SzString *kc;
    SzString *kz;
    SzString *va;
    SzString *vb;
    SzString *vc;
    SzMap *m1;
    SzMap *m2;
    SzMap *m3;
    SzMap *gone;
    SzMap *miss;
    SzMap *two;
    SzList *ks;
    SzList *ks2;
    void *k1;
    void *k2;
    void *k3;
    SzMap *i1;
    SzMap *i2;
    SzMap *i3;
    SzMap *i4;
    sz_alloc_stats(&base_bytes, &base_count);
    ka = sz_string_from_cstr("a");
    kb = sz_string_from_cstr("b");
    kc = sz_string_from_cstr("c");
    kz = sz_string_from_cstr("z");
    va = sz_string_from_cstr("1");
    vb = sz_string_from_cstr("2");
    vc = sz_string_from_cstr("3");
    m1 = sz_map_set(NULL, ka, va, 1);
    m2 = sz_map_set(m1, kb, vb, 1);
    assert(sz_map_size(m2) == 2);
    ks = sz_map_keys(m2);
    assert(sz_list_len(ks) == 2);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(ks)), "a") == 0);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(sz_list_tail(ks))), "b") ==
           0);
    sz_list_free(ks);
    {
      SzList *vs = sz_map_values(m2);
      assert(sz_list_len(vs) == 2);
      assert(strcmp(sz_string_cstr((SzString *)sz_list_head(vs)), "1") == 0);
      assert(strcmp(sz_string_cstr((SzString *)sz_list_head(sz_list_tail(vs))), "2") ==
             0);
      sz_list_free(vs);
    }
    gone = sz_map_remove(m2, kb);
    assert(sz_map_contains(gone, kb) == 0);
    assert(sz_map_contains(m2, kb) == 1);
    assert(sz_map_size(gone) == 1);
    miss = sz_map_remove(m2, kz);
    assert(miss == m2);
    assert(sz_map_size(miss) == 2);
    sz_release(miss);
    m3 = sz_map_set(m2, kc, vc, 1);
    two = sz_map_remove(m3, kb);
    assert(sz_map_size(two) == 2);
    assert(sz_map_contains(two, ka) == 1);
    assert(sz_map_contains(two, kc) == 1);
    assert(sz_map_contains(two, kb) == 0);
    ks2 = sz_map_keys(two);
    assert(sz_list_len(ks2) == 2);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(ks2)), "a") == 0);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(sz_list_tail(ks2))), "c") ==
           0);
    sz_list_free(ks2);
    k1 = sz_box_i64(1);
    k2 = sz_box_i64(2);
    k3 = sz_box_i64(3);
    i1 = sz_map_set(NULL, k2, va, 0);
    i2 = sz_map_set(i1, k1, va, 0);
    i3 = sz_map_set(i2, k3, va, 0);
    i4 = sz_map_remove(i3, k2);
    assert(sz_map_size(i4) == 2);
    assert(sz_map_contains(i4, k1) == 1);
    assert(sz_map_contains(i4, k3) == 1);
    assert(sz_map_contains(i4, k2) == 0);
    sz_release(i4);
    sz_release(i3);
    sz_release(i2);
    sz_release(i1);
    sz_release(k1);
    sz_release(k2);
    sz_release(k3);
    sz_release(two);
    sz_release(m3);
    sz_release(gone);
    sz_release(m2);
    sz_release(m1);
    sz_string_free(ka);
    sz_string_free(kb);
    sz_string_free(kc);
    sz_string_free(kz);
    sz_string_free(va);
    sz_string_free(vb);
    sz_string_free(vc);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Persistent set union / intersect / diff. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *kx;
    SzString *ky;
    SzString *kz;
    SzMap *a0;
    SzMap *a;
    SzMap *b0;
    SzMap *b;
    SzMap *u;
    SzMap *isect;
    SzMap *d;
    SzMap *tmp;
    SzList *ks;
    sz_alloc_stats(&base_bytes, &base_count);
    kx = sz_string_from_cstr("x");
    ky = sz_string_from_cstr("y");
    kz = sz_string_from_cstr("z");
    a0 = sz_map_set(NULL, kx, NULL, 1);
    a = sz_map_set(a0, ky, NULL, 1);
    b0 = sz_map_set(NULL, ky, NULL, 1);
    b = sz_map_set(b0, kz, NULL, 1);
    u = sz_set_union(a, b);
    assert(sz_map_size(u) == 3);
    assert(sz_map_contains(u, kx) == 1);
    assert(sz_map_contains(u, ky) == 1);
    assert(sz_map_contains(u, kz) == 1);
    ks = sz_map_keys(u);
    assert(sz_list_len(ks) == 3);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(ks)), "x") == 0);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(sz_list_tail(ks))), "y") ==
           0);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(
                      sz_list_tail(sz_list_tail(ks)))),
                  "z") == 0);
    sz_list_free(ks);
    isect = sz_set_intersect(a, b);
    assert(sz_map_size(isect) == 1);
    assert(sz_map_contains(isect, ky) == 1);
    d = sz_set_diff(a, b);
    assert(sz_map_size(d) == 1);
    assert(sz_map_contains(d, kx) == 1);
    tmp = sz_set_union(a, NULL);
    assert(tmp == a);
    sz_release(tmp);
    tmp = sz_set_union(NULL, b);
    assert(tmp == b);
    sz_release(tmp);
    assert(sz_set_intersect(NULL, b) == NULL);
    assert(sz_set_intersect(a, NULL) == NULL);
    assert(sz_set_diff(NULL, b) == NULL);
    tmp = sz_set_diff(a, NULL);
    assert(tmp == a);
    sz_release(tmp);
    tmp = sz_set_union(a, a);
    assert(sz_map_size(tmp) == 2);
    sz_release(tmp);
    sz_release(d);
    sz_release(isect);
    sz_release(u);
    sz_release(b);
    sz_release(b0);
    sz_release(a);
    sz_release(a0);
    sz_string_free(kx);
    sz_string_free(ky);
    sz_string_free(kz);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Persistent map union / intersect / diff keep values. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *ka;
    SzString *kb;
    SzString *kc;
    SzString *v1;
    SzString *v2;
    SzString *v9;
    SzString *v3;
    SzMap *a0;
    SzMap *a;
    SzMap *b0;
    SzMap *b;
    SzMap *u;
    SzMap *isect;
    SzMap *d;
    SzMap *tmp;
    SzList *vs;
    sz_alloc_stats(&base_bytes, &base_count);
    ka = sz_string_from_cstr("a");
    kb = sz_string_from_cstr("b");
    kc = sz_string_from_cstr("c");
    v1 = sz_string_from_cstr("1");
    v2 = sz_string_from_cstr("2");
    v9 = sz_string_from_cstr("9");
    v3 = sz_string_from_cstr("3");
    a0 = sz_map_set(NULL, ka, v1, 1);
    a = sz_map_set(a0, kb, v2, 1);
    b0 = sz_map_set(NULL, kb, v9, 1);
    b = sz_map_set(b0, kc, v3, 1);
    u = sz_map_union(a, b);
    assert(sz_map_size(u) == 3);
    assert(strcmp(sz_string_cstr((SzString *)sz_map_get_or(u, ka, NULL)), "1") ==
           0);
    assert(strcmp(sz_string_cstr((SzString *)sz_map_get_or(u, kb, NULL)), "9") ==
           0);
    assert(strcmp(sz_string_cstr((SzString *)sz_map_get_or(u, kc, NULL)), "3") ==
           0);
    vs = sz_map_values(u);
    assert(sz_list_len(vs) == 3);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(vs)), "1") == 0);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(sz_list_tail(vs))),
                  "9") == 0);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(
                      sz_list_tail(sz_list_tail(vs)))),
                  "3") == 0);
    sz_list_free(vs);
    isect = sz_map_intersect(a, b);
    assert(sz_map_size(isect) == 1);
    assert(strcmp(sz_string_cstr((SzString *)sz_map_get_or(isect, kb, NULL)),
                  "2") == 0);
    d = sz_map_diff(a, b);
    assert(sz_map_size(d) == 1);
    assert(strcmp(sz_string_cstr((SzString *)sz_map_get_or(d, ka, NULL)), "1") ==
           0);
    tmp = sz_map_union(a, NULL);
    assert(tmp == a);
    sz_release(tmp);
    tmp = sz_map_union(NULL, b);
    assert(tmp == b);
    sz_release(tmp);
    assert(sz_map_intersect(NULL, b) == NULL);
    assert(sz_map_intersect(a, NULL) == NULL);
    assert(sz_map_diff(NULL, b) == NULL);
    tmp = sz_map_diff(a, NULL);
    assert(tmp == a);
    sz_release(tmp);
    tmp = sz_map_union(a, a);
    assert(sz_map_size(tmp) == 2);
    assert(strcmp(sz_string_cstr((SzString *)sz_map_get_or(tmp, kb, NULL)),
                  "2") == 0);
    sz_release(tmp);
    sz_release(d);
    sz_release(isect);
    sz_release(u);
    sz_release(b);
    sz_release(b0);
    sz_release(a);
    sz_release(a0);
    sz_string_free(ka);
    sz_string_free(kb);
    sz_string_free(kc);
    sz_string_free(v1);
    sz_string_free(v2);
    sz_string_free(v9);
    sz_string_free(v3);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Persistent set subset / disjoint. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *kx;
    SzString *ky;
    SzString *kz;
    SzMap *a0;
    SzMap *a;
    SzMap *b0;
    SzMap *b;
    SzMap *z;
    sz_alloc_stats(&base_bytes, &base_count);
    kx = sz_string_from_cstr("x");
    ky = sz_string_from_cstr("y");
    kz = sz_string_from_cstr("z");
    a0 = sz_map_set(NULL, kx, NULL, 1);
    a = sz_map_set(a0, ky, NULL, 1);
    b0 = sz_map_set(NULL, ky, NULL, 1);
    b = sz_map_set(b0, kz, NULL, 1);
    z = sz_map_set(NULL, kz, NULL, 1);
    assert(sz_set_is_subset(a0, a) == 1);
    assert(sz_set_is_subset(a, a) == 1);
    assert(sz_set_is_subset(a, b) == 0);
    assert(sz_set_is_subset(NULL, a) == 1);
    assert(sz_set_is_subset(a, NULL) == 0);
    assert(sz_set_is_disjoint(a, z) == 1);
    assert(sz_set_is_disjoint(a, b) == 0);
    assert(sz_set_is_disjoint(NULL, a) == 1);
    assert(sz_set_is_disjoint(a, NULL) == 1);
    sz_release(z);
    sz_release(b);
    sz_release(b0);
    sz_release(a);
    sz_release(a0);
    sz_string_free(kx);
    sz_string_free(ky);
    sz_string_free(kz);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Structural keys share one order with equality. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    void *p12 = NULL, *p19 = NULL, *p21 = NULL;
    void *red = NULL, *blue = NULL;
    void *bf = NULL, *bt = NULL;
    void *i1 = NULL, *i2 = NULL;
    void *f15 = NULL, *f25 = NULL;
    void *t1a = NULL, *t1b = NULL, *t2a = NULL;
    SzList *l1 = NULL, *l10 = NULL, *l2 = NULL;
    SzString *sa = NULL, *sb = NULL, *sc = NULL;
    SzMap *m0 = NULL, *m1 = NULL, *rec = NULL;
    SzMap *r0 = NULL, *r1 = NULL, *rev = NULL, *rm = NULL;
    SzMap *e0 = NULL, *en = NULL;
    SzMap *b0 = NULL, *bm = NULL;
    SzMap *n0 = NULL, *nm = NULL;
    SzMap *f0 = NULL, *fm = NULL;
    SzMap *u0 = NULL, *u1 = NULL, *um = NULL;
    SzMap *l0 = NULL, *l1m = NULL, *lm = NULL;
    SzList *rk = NULL, *ek = NULL, *bk = NULL, *nk = NULL, *fk = NULL;
    SzList *uk = NULL, *lk = NULL;
    sz_alloc_stats(&base_bytes, &base_count);
    sa = sz_string_from_cstr("a");
    sb = sz_string_from_cstr("b");
    sc = sz_string_from_cstr("c");
    p12 = test_point(1, 2);
    p19 = test_point(1, 9);
    p21 = test_point(2, 1);
    m0 = sz_map_set(NULL, p21, sc, 1);
    m1 = sz_map_set(m0, p19, sb, 1);
    rec = sz_map_set(m1, p12, sa, 1);
    rk = sz_map_keys(rec);
    assert(sz_ptr_eq(sz_list_at(rk, 0), p12) == 1);
    assert(sz_ptr_eq(sz_list_at(rk, 1), p19) == 1);
    assert(sz_ptr_eq(sz_list_at(rk, 2), p21) == 1);
    assert(sz_map_contains(rec, sa) == 0);
    r0 = sz_map_set(NULL, p12, sa, 1);
    r1 = sz_map_set(r0, p19, sb, 1);
    rev = sz_map_set(r1, p21, sc, 1);
    assert(sz_ptr_eq(rec, rev) == 1);
    rm = sz_map_remove(rec, p21);
    assert(sz_map_contains(rm, p21) == 0);
    assert(sz_map_contains(rm, p12) == 1);
    red = sz_adt_new(0, NULL);
    blue = sz_adt_new(1, NULL);
    e0 = sz_map_set(NULL, blue, sb, 1);
    en = sz_map_set(e0, red, sa, 1);
    ek = sz_map_keys(en);
    assert(sz_ptr_eq(sz_list_at(ek, 0), red) == 1);
    assert(sz_ptr_eq(sz_list_at(ek, 1), blue) == 1);
    bf = sz_box_i64(0);
    bt = sz_box_i64(1);
    b0 = sz_map_set(NULL, bt, sa, 1);
    bm = sz_map_set(b0, bf, sb, 1);
    bk = sz_map_keys(bm);
    assert(sz_unbox_i64(sz_list_at(bk, 0)) == 0);
    assert(sz_unbox_i64(sz_list_at(bk, 1)) == 1);
    i1 = sz_box_i64(1);
    i2 = sz_box_i64(2);
    n0 = sz_map_set(NULL, i2, sa, 0);
    nm = sz_map_set(n0, i1, sb, 0);
    nk = sz_map_keys(nm);
    assert(sz_unbox_i64(sz_list_at(nk, 0)) == 1);
    assert(sz_unbox_i64(sz_list_at(nk, 1)) == 2);
    f15 = test_fbox(1.5);
    f25 = test_fbox(2.5);
    assert(sz_unbox_i64(f15) < sz_unbox_i64(f25));
    f0 = sz_map_set(NULL, f25, sa, 1);
    fm = sz_map_set(f0, f15, sb, 1);
    fk = sz_map_keys(fm);
    assert(sz_ptr_eq(sz_list_at(fk, 0), f15) == 1);
    assert(sz_ptr_eq(sz_list_at(fk, 1), f25) == 1);
    t1a = test_tup(1, "a");
    t1b = test_tup(1, "b");
    t2a = test_tup(2, "a");
    u0 = sz_map_set(NULL, t2a, sa, 1);
    u1 = sz_map_set(u0, t1b, sb, 1);
    um = sz_map_set(u1, t1a, sc, 1);
    uk = sz_map_keys(um);
    assert(sz_ptr_eq(sz_list_at(uk, 0), t1a) == 1);
    assert(sz_ptr_eq(sz_list_at(uk, 1), t1b) == 1);
    assert(sz_ptr_eq(sz_list_at(uk, 2), t2a) == 1);
    l1 = test_i1(1);
    l10 = test_i2(1, 0);
    l2 = test_i1(2);
    l0 = sz_map_set(NULL, l2, sc, 1);
    l1m = sz_map_set(l0, l10, sb, 1);
    lm = sz_map_set(l1m, l1, sa, 1);
    lk = sz_map_keys(lm);
    assert(sz_ptr_eq(sz_list_at(lk, 0), l1) == 1);
    assert(sz_ptr_eq(sz_list_at(lk, 1), l10) == 1);
    assert(sz_ptr_eq(sz_list_at(lk, 2), l2) == 1);
    assert(sz_map_contains(lm, l10) == 1);
    sz_release(lk);
    sz_release(lm);
    sz_release(l1m);
    sz_release(l0);
    sz_release(l2);
    sz_release(l10);
    sz_release(l1);
    sz_release(uk);
    sz_release(um);
    sz_release(u1);
    sz_release(u0);
    sz_release(t2a);
    sz_release(t1b);
    sz_release(t1a);
    sz_release(fk);
    sz_release(fm);
    sz_release(f0);
    sz_release(f25);
    sz_release(f15);
    sz_release(nk);
    sz_release(nm);
    sz_release(n0);
    sz_release(i2);
    sz_release(i1);
    sz_release(bk);
    sz_release(bm);
    sz_release(b0);
    sz_release(bt);
    sz_release(bf);
    sz_release(ek);
    sz_release(en);
    sz_release(e0);
    sz_release(blue);
    sz_release(red);
    sz_release(rm);
    sz_release(rev);
    sz_release(r1);
    sz_release(r0);
    sz_release(rk);
    sz_release(rec);
    sz_release(m1);
    sz_release(m0);
    sz_release(p21);
    sz_release(p19);
    sz_release(p12);
    sz_release(sc);
    sz_release(sb);
    sz_release(sa);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Balanced map: sorted inserts stay shallow. Remove stays balanced.
   * The old tree keeps its entries (persistence). */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzMap *m = NULL;
    SzMap *next;
    int64_t i;
    sz_alloc_stats(&base_bytes, &base_count);
    for (i = 0; i < 10000; i++) {
      void *k = sz_box_i64(i);
      next = sz_map_set(m, k, NULL, 0);
      sz_release(k);
      sz_release(m);
      m = next;
    }
    assert(sz_map_size(m) == 10000);
    /* Weight balance keeps height near 2*log2(n). 34 covers 10000. */
    assert(map_test_depth(m) <= 34);
    for (i = 0; i < 10000; i += 97) {
      void *k = sz_box_i64(i);
      assert(sz_map_contains(m, k) == 1);
      sz_release(k);
    }
    {
      SzMap *half = m;
      sz_retain(half);
      for (i = 0; i < 10000; i += 2) {
        void *k = sz_box_i64(i);
        next = sz_map_remove(half, k);
        sz_release(k);
        sz_release(half);
        half = next;
      }
      assert(sz_map_size(half) == 5000);
      assert(map_test_depth(half) <= 34);
      for (i = 1; i < 10000; i += 194) {
        void *k = sz_box_i64(i);
        assert(sz_map_contains(half, k) == 1);
        sz_release(k);
      }
      sz_release(half);
    }
    assert(sz_map_size(m) == 10000);
    sz_release(m);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Map.filter / mapValues / exists / forall. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *ka;
    SzString *kb;
    SzString *kc;
    SzString *va;
    SzString *vb;
    SzString *vc;
    SzMap *m0;
    SzMap *m1;
    SzMap *m2;
    SzMap *kept;
    SzMap *mapped;
    SzList *vals;
    sz_alloc_stats(&base_bytes, &base_count);
    ka = sz_string_from_cstr("a");
    kb = sz_string_from_cstr("b");
    kc = sz_string_from_cstr("c");
    va = sz_string_from_cstr("1");
    vb = sz_string_from_cstr("b");
    vc = sz_string_from_cstr("3");
    m0 = sz_map_set(NULL, ka, va, 1);
    m1 = sz_map_set(m0, kb, vb, 1);
    m2 = sz_map_set(m1, kc, vc, 1);
    kept = sz_map_filter(m2, keep_not_b, NULL);
    assert(sz_map_size(kept) == 2);
    assert(sz_map_contains(kept, ka) == 1);
    assert(sz_map_contains(kept, kb) == 0);
    assert(sz_map_contains(kept, kc) == 1);
    assert(sz_map_exists(m2, keep_a, NULL) == 0);
    assert(sz_map_exists(m2, keep_not_b, NULL) == 1);
    assert(sz_map_forall(m2, keep_not_b, NULL) == 0);
    assert(sz_map_forall(kept, keep_not_b, NULL) == 1);
    assert(sz_map_filter(NULL, keep_not_b, NULL) == NULL);
    assert(sz_map_exists(NULL, keep_a, NULL) == 0);
    assert(sz_map_forall(NULL, keep_a, NULL) == 1);
    mapped = sz_map_map_values(kept, map_id, NULL);
    assert(sz_map_size(mapped) == 2);
    vals = sz_map_values(mapped);
    assert(sz_list_len(vals) == 2);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(vals)), "1") == 0);
    assert(sz_map_map_values(NULL, map_id, NULL) == NULL);
    sz_list_free(vals);
    sz_release(mapped);
    sz_release(kept);
    sz_release(m2);
    sz_release(m1);
    sz_release(m0);
    sz_string_free(ka);
    sz_string_free(kb);
    sz_string_free(kc);
    sz_string_free(va);
    sz_string_free(vb);
    sz_string_free(vc);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Set.filter / map / exists / forall. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzString *kx;
    SzString *ky;
    SzString *kz;
    SzMap *s0;
    SzMap *s1;
    SzMap *s2;
    SzMap *kept;
    SzMap *mapped;
    SzList *keys;
    sz_alloc_stats(&base_bytes, &base_count);
    kx = sz_string_from_cstr("a");
    ky = sz_string_from_cstr("b");
    kz = sz_string_from_cstr("c");
    s0 = sz_map_set(NULL, kx, NULL, 1);
    s1 = sz_map_set(s0, ky, NULL, 1);
    s2 = sz_map_set(s1, kz, NULL, 1);
    kept = sz_set_filter(s2, keep_not_b, NULL);
    assert(sz_map_size(kept) == 2);
    assert(sz_map_contains(kept, kx) == 1);
    assert(sz_map_contains(kept, ky) == 0);
    assert(sz_set_exists(s2, keep_a, NULL) == 1);
    assert(sz_set_exists(s2, keep_none, NULL) == 0);
    assert(sz_set_forall(s2, keep_not_b, NULL) == 0);
    assert(sz_set_forall(kept, keep_not_b, NULL) == 1);
    assert(sz_set_filter(NULL, keep_not_b, NULL) == NULL);
    assert(sz_set_exists(NULL, keep_a, NULL) == 0);
    assert(sz_set_forall(NULL, keep_a, NULL) == 1);
    mapped = sz_set_map(kept, str_take1, NULL, 1);
    assert(sz_map_size(mapped) == 2);
    keys = sz_map_keys(mapped);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_head(keys)), "a") == 0);
    assert(strcmp(sz_string_cstr((SzString *)sz_list_at(keys, 1)), "c") == 0);
    {
      SzString *aa = sz_string_from_cstr("aa");
      SzString *ab = sz_string_from_cstr("ab");
      SzMap *one = sz_map_set(NULL, aa, NULL, 1);
      SzMap *two = sz_map_set(one, ab, NULL, 1);
      SzMap *collapsed = sz_set_map(two, str_take1, NULL, 1);
      assert(sz_map_size(collapsed) == 1);
      sz_release(collapsed);
      sz_release(two);
      sz_release(one);
      sz_string_free(aa);
      sz_string_free(ab);
    }
    assert(sz_set_map(NULL, str_take1, NULL, 1) == NULL);
    sz_list_free(keys);
    sz_release(mapped);
    sz_release(kept);
    sz_release(s2);
    sz_release(s1);
    sz_release(s0);
    sz_string_free(kx);
    sz_string_free(ky);
    sz_string_free(kz);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* IO graph and fiber structs drop after unsafe_run. */
  {
    size_t base_bytes = 0, base_count = 0;
    size_t live_bytes = 0, live_count = 0;
    SzIoResult r;
    sz_alloc_stats(&base_bytes, &base_count);
    r = sz_io_unsafe_run(fm_drop(pure_drop(NULL), cont_pure_unit, NULL));
    assert(r.ok);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
    r = sz_io_unsafe_run(repeat_n_drop(1, pure_drop(NULL)));
    assert(r.ok);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count);
    assert(live_bytes == base_bytes);
  }

  /* Fault injection: fail the Nth Fs op. */
  {
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_FAULT_KIND", "fs", 1);
    setenv("SCUZZ_FAULT_N", "1", 1);
    sz_testrt_install();
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("note.txt"), sz_string_from_cstr("hi")));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "injected fault") != NULL);
    sz_error_free(r.error);
    sz_testrt_reset();
    unsetenv("SCUZZ_FAULT_KIND");
    unsetenv("SCUZZ_FAULT_N");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* Fault injection: drop a Net stub response. */
  {
    SzString *url;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_FAULT_KIND", "net", 1);
    setenv("SCUZZ_FAULT_N", "1", 1);
    setenv("SCUZZ_FAULT_MODE", "drop", 1);
    sz_testrt_install();
    sz_testrt_net_stub("http://example.test/v1", "ok");
    url = sz_string_from_cstr("http://example.test/v1");
    r = sz_io_unsafe_run(sz_net_http_get(url, NULL));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "dropped") != NULL);
    sz_error_free(r.error);
    sz_release(url);
    sz_testrt_reset();
    unsetenv("SCUZZ_FAULT_MODE");
    unsetenv("SCUZZ_FAULT_KIND");
    unsetenv("SCUZZ_FAULT_N");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* Fault injection: corrupt a Net stub body. */
  {
    SzString *url;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_FAULT_KIND", "net", 1);
    setenv("SCUZZ_FAULT_N", "1", 1);
    setenv("SCUZZ_FAULT_MODE", "corrupt", 1);
    sz_testrt_install();
    sz_testrt_net_stub("http://example.test/v1", "ok");
    url = sz_string_from_cstr("http://example.test/v1");
    r = sz_io_unsafe_run(sz_net_http_get(url, NULL));
    assert(r.ok);
    assert(r.value);
    assert(strcmp(http_resp_body_cstr(r.value), "ok!") == 0);
    sz_release(r.value);
    sz_release(url);
    sz_testrt_reset();
    unsetenv("SCUZZ_FAULT_MODE");
    unsetenv("SCUZZ_FAULT_KIND");
    unsetenv("SCUZZ_FAULT_N");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* Fault on Net fails before loopback mailbox offer. */
  {
    SzString *url;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_FAULT_KIND", "net", 1);
    setenv("SCUZZ_FAULT_N", "1", 1);
    sz_testrt_install();
    url = sz_string_from_cstr("http://127.0.0.1:8080/ping");
    r = sz_io_unsafe_run(sz_net_http_get(url, NULL));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "injected fault") != NULL);
    sz_error_free(r.error);
    sz_release(url);
    sz_testrt_reset();
    unsetenv("SCUZZ_FAULT_KIND");
    unsetenv("SCUZZ_FAULT_N");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* Fault injection: fail the Nth Queue op. */
  {
    SzQueue *q;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_FAULT_KIND", "queue", 1);
    setenv("SCUZZ_FAULT_N", "1", 1);
    sz_testrt_install();
    q = sz_queue_make();
    r = sz_io_unsafe_run(sz_queue_offer_cstr(q, "x"));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "Queue.offer") != NULL);
    sz_error_free(r.error);
    sz_queue_free(q);
    sz_testrt_reset();
    unsetenv("SCUZZ_FAULT_KIND");
    unsetenv("SCUZZ_FAULT_N");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* A storm faults the n-th Fs call and every later Fs call. */
  {
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_FAULT_KIND", "fs", 1);
    setenv("SCUZZ_FAULT_N", "2", 1);
    setenv("SCUZZ_FAULT_STORM", "1", 1);
    sz_testrt_install();
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("a.txt"), sz_string_from_cstr("one")));
    assert(r.ok);
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("b.txt"), sz_string_from_cstr("two")));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "injected fault") != NULL);
    sz_error_free(r.error);
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("c.txt"), sz_string_from_cstr("three")));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "injected fault") != NULL);
    sz_error_free(r.error);
    sz_testrt_reset();
    unsetenv("SCUZZ_FAULT_STORM");
    unsetenv("SCUZZ_FAULT_KIND");
    unsetenv("SCUZZ_FAULT_N");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* One call still faults only the n-th Fs op. */
  {
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_FAULT_KIND", "fs", 1);
    setenv("SCUZZ_FAULT_N", "2", 1);
    sz_testrt_install();
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("a.txt"), sz_string_from_cstr("one")));
    assert(r.ok);
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("b.txt"), sz_string_from_cstr("two")));
    assert(!r.ok);
    sz_error_free(r.error);
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("c.txt"), sz_string_from_cstr("three")));
    assert(r.ok);
    r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr("c.txt")));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "three") == 0);
    sz_release(r.value);
    sz_testrt_reset();
    unsetenv("SCUZZ_FAULT_KIND");
    unsetenv("SCUZZ_FAULT_N");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* A partial write builds the new bytes and keeps the previous file. */
  {
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_FAULT_KIND", "fs", 1);
    setenv("SCUZZ_FAULT_N", "1", 1);
    setenv("SCUZZ_FAULT_PARTIAL", "1", 1);
    sz_testrt_install();
    sz_testrt_fault_hold();
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("note.txt"), sz_string_from_cstr("old")));
    assert(r.ok);
    sz_testrt_fault_release();
    r = sz_io_unsafe_run(sz_fs_write(sz_string_from_cstr("note.txt"),
                                     sz_string_from_cstr("new-body")));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "partial write") != NULL);
    sz_error_free(r.error);
    r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr("note.txt")));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "old") == 0);
    sz_release(r.value);
    r = sz_io_unsafe_run(sz_fs_write(sz_string_from_cstr("fresh.txt"),
                                     sz_string_from_cstr("hello")));
    assert(r.ok);
    sz_testrt_reset();
    unsetenv("SCUZZ_FAULT_PARTIAL");
    unsetenv("SCUZZ_FAULT_KIND");
    unsetenv("SCUZZ_FAULT_N");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* Seed 1 stays one call. Seed 145 storms. Seed 289 discards the write. */
  {
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_FAULT_SEED", "1", 1);
    sz_testrt_install();
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("s.txt"), sz_string_from_cstr("a")));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "injected fault") != NULL);
    sz_error_free(r.error);
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("s.txt"), sz_string_from_cstr("b")));
    assert(r.ok);
    sz_testrt_reset();
    setenv("SCUZZ_FAULT_SEED", "145", 1);
    sz_testrt_install();
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("s.txt"), sz_string_from_cstr("a")));
    assert(!r.ok);
    sz_error_free(r.error);
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("s.txt"), sz_string_from_cstr("b")));
    assert(!r.ok);
    sz_error_free(r.error);
    sz_testrt_reset();
    setenv("SCUZZ_FAULT_SEED", "289", 1);
    sz_testrt_install();
    sz_testrt_fault_hold();
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("s.txt"), sz_string_from_cstr("old")));
    assert(r.ok);
    sz_testrt_fault_release();
    r = sz_io_unsafe_run(
        sz_fs_write(sz_string_from_cstr("s.txt"), sz_string_from_cstr("new-body")));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message), "partial write") != NULL);
    sz_error_free(r.error);
    r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr("s.txt")));
    assert(r.ok);
    assert(strcmp(sz_string_cstr((SzString *)r.value), "old") == 0);
    sz_release(r.value);
    sz_testrt_reset();
    unsetenv("SCUZZ_FAULT_SEED");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* An error after replacement retains complete bytes. */
  {
    const int seeds[] = {577, 721};
    for (int i = 0; i < 3; ++i) {
      char seed[16];
      setenv("SCUZZ_TESTRT", "1", 1);
      sz_testrt_oracles_refresh();
      if (i == 2) {
        setenv("SCUZZ_FAULT_KIND", "fs", 1);
        setenv("SCUZZ_FAULT_N", "1", 1);
        setenv("SCUZZ_FAULT_AFTER", "1", 1);
      } else {
        snprintf(seed, sizeof seed, "%d", seeds[i]);
        setenv("SCUZZ_FAULT_SEED", seed, 1);
      }
      sz_testrt_install();
      sz_testrt_fault_hold();
      r = sz_io_unsafe_run(sz_fs_write(sz_string_from_cstr("written.txt"),
                                     sz_string_from_cstr("old")));
      assert(r.ok);
      sz_testrt_fault_release();
      r = sz_io_unsafe_run(sz_fs_write(sz_string_from_cstr("written.txt"),
                                     sz_string_from_cstr("new bytes")));
      assert(!r.ok && r.error);
      assert(strcmp(sz_string_cstr(r.error->message),
                    "Fs: error after replacement") == 0);
      sz_error_free(r.error);
      sz_testrt_fault_hold();
      r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr("written.txt")));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "new bytes") == 0);
      sz_release(r.value);
      sz_testrt_fault_release();
      r = sz_io_unsafe_run(sz_fs_write(sz_string_from_cstr("created.txt"),
                                     sz_string_from_cstr("complete")));
      assert(r.ok == (i != 1));
      if (!r.ok)
        sz_error_free(r.error);
      sz_testrt_fault_hold();
      r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr("created.txt")));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), "complete") == 0);
      sz_release(r.value);
      sz_testrt_fault_release();
      sz_testrt_reset();
      unsetenv("SCUZZ_FAULT_SEED");
      unsetenv("SCUZZ_FAULT_KIND");
      unsetenv("SCUZZ_FAULT_N");
      unsetenv("SCUZZ_FAULT_AFTER");
      sz_testrt_install();
      r = sz_io_unsafe_run(sz_fs_write(sz_string_from_cstr("reset.txt"),
                                     sz_string_from_cstr("plain")));
      assert(r.ok);
      sz_testrt_reset();
      unsetenv("SCUZZ_TESTRT");
      sz_testrt_oracles_refresh();
    }
  }

  /* A recorded fault plan reaches a later file operation. */
  {
    const char *plans[] = {"fs:fail:25", "fs:partial:25", "fs:after:25"};
    const char *errors[] = {"Fs: injected fault", "Fs: partial write", "Fs: error after replacement"};
    for (int i = 0; i < 3; ++i) {
      setenv("SCUZZ_TESTRT", "1", 1);
      setenv("SCUZZ_FAULT_SEED", plans[i], 1);
      sz_testrt_oracles_refresh();
      sz_testrt_install();
      sz_testrt_fault_hold();
      r = sz_io_unsafe_run(sz_fs_write(sz_string_from_cstr("late.txt"), sz_string_from_cstr("old")));
      assert(r.ok);
      sz_testrt_fault_release();
      for (int call = 1; call < 25; ++call) {
        r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr("late.txt")));
        assert(r.ok);
        sz_release(r.value);
      }
      r = sz_io_unsafe_run(sz_fs_write(sz_string_from_cstr("late.txt"), sz_string_from_cstr("new bytes")));
      assert(!r.ok && r.error);
      assert(strcmp(sz_string_cstr(r.error->message), errors[i]) == 0);
      sz_error_free(r.error);
      r = sz_io_unsafe_run(sz_fs_read(sz_string_from_cstr("late.txt")));
      assert(r.ok);
      assert(strcmp(sz_string_cstr((SzString *)r.value), i == 2 ? "new bytes" : "old") == 0);
      sz_release(r.value);
      r = sz_io_unsafe_run(sz_fs_write(sz_string_from_cstr("late.txt"), sz_string_from_cstr("retry")));
      assert(r.ok);
      sz_testrt_reset();
      unsetenv("SCUZZ_FAULT_SEED");
      unsetenv("SCUZZ_TESTRT");
      sz_testrt_oracles_refresh();
    }
  }

  /* Deadlock oracle: all fibers parked with no timer pending. */
  {
    SzQueue *q = sz_queue_make();
    r = sz_io_unsafe_run(sz_queue_take(q));
    assert(!r.ok);
    assert(r.error &&
           strstr(sz_string_cstr(r.error->message),
                  "all fibers parked with no timer pending") != NULL);
    sz_error_free(r.error);
    sz_queue_free(q);
  }

  /* Leak oracle: heap growth across an idle snapshot fails. */
  {
    pid_t pid;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      void *p;
      sz_testrt_ui_idle_snapshot();
      p = sz_alloc(128);
      (void)p;
      sz_testrt_ui_idle_check();
      _exit(0);
    }
    assert(wait_aborted(pid));
    sz_testrt_ui_idle_snapshot();
    sz_testrt_ui_idle_check();
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* Heap baseline: growth vs the session/process snapshot fails. */
  {
    pid_t pid;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    sz_testrt_heap_baseline_snapshot();
    sz_testrt_heap_baseline_check();
    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      void *p;
      sz_testrt_heap_baseline_snapshot();
      p = sz_alloc(128);
      (void)p;
      sz_testrt_heap_baseline_check();
      _exit(0);
    }
    assert(wait_aborted(pid));
    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      void *p;
      sz_testrt_session_baseline_snapshot();
      p = sz_alloc(64);
      (void)p;
      sz_testrt_session_baseline_check();
      _exit(0);
    }
    assert(wait_aborted(pid));
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* Session baseline: byte drift at equal block count is retained end-state,
     not a leak. Replacing a block with a larger one must not fail. */
  {
    SzString *a;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    a = sz_string_from_cstr("a");
    sz_testrt_session_baseline_snapshot();
    sz_release(a);
    a = sz_string_from_cstr("abcdef");
    sz_testrt_session_baseline_check();
    sz_release(a);
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* Acquire/release: leftover retain fails; double release fails. */
  {
    pid_t pid;
    SzString *s;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    s = sz_string_from_cstr("pair");
    sz_testrt_heap_baseline_snapshot();
    sz_retain(s);
    sz_release(s);
    sz_testrt_heap_baseline_check();
    sz_release(s);
    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      SzString *p = sz_string_from_cstr("retain");
      sz_testrt_heap_baseline_snapshot();
      sz_retain(p);
      sz_testrt_heap_baseline_check();
      _exit(0);
    }
    assert(wait_aborted(pid));
    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      SzString *p = sz_string_from_cstr("twice");
      sz_release(p);
      sz_release(p);
      _exit(0);
    }
    assert(wait_aborted(pid));
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* Finalizer-on-cancel: a skipped unstepped IO.ensure fails. The left side
   * of IO.both fails first, so the right fiber is cancelled before its first
   * step while its cur is still the ENSURE node. */
  {
    pid_t pid;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      sz_testrt_plant_skip_unstepped_ensure();
      (void)sz_io_unsafe_run(both_drop(
          fail_drop(sz_error_new(1, "left")),
          ensure_drop(sz_io_sleep_ms(1000), pure_drop(NULL))));
      _exit(0);
    }
    assert(wait_aborted(pid));
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* No parked fibers at quiescence: a leftover forked waiter fails. */
  {
    pid_t pid;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      SzQueue *q = sz_queue_make();
      sz_testrt_plant_skip_orphan_cancel();
      (void)sz_io_unsafe_run(
          fm_drop(fork_drop(sz_queue_take(q)), after_fork_ignore, NULL));
      _exit(0);
    }
    assert(wait_aborted(pid));
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* Compact drive tokens: ctor / list / fields. */
  {
    char inner[192];
    char f0[192];
    char f1[192];
    assert(sz_drive_uncons("None", "None", inner, (int)sizeof inner));
    assert(inner[0] == 0);
    assert(sz_drive_uncons("Some(3)", "Some", inner, (int)sizeof inner));
    assert(strcmp(inner, "3") == 0);
    assert(sz_drive_uncons("Point(3,5)", "Point", inner, (int)sizeof inner));
    assert(strcmp(inner, "3,5") == 0);
    assert(sz_drive_nfields(inner) == 2);
    assert(sz_drive_field(inner, 0, f0, (int)sizeof f0));
    assert(sz_drive_field(inner, 1, f1, (int)sizeof f1));
    assert(strcmp(f0, "3") == 0);
    assert(strcmp(f1, "5") == 0);
    assert(sz_drive_uncons("Some(Point(1,2))", "Some", inner, (int)sizeof inner));
    assert(strcmp(inner, "Point(1,2)") == 0);
    assert(sz_drive_uncons_list("[1,2,3]", inner, (int)sizeof inner));
    assert(strcmp(inner, "1,2,3") == 0);
    assert(sz_drive_nfields(inner) == 3);
    assert(sz_drive_uncons_list("[]", inner, (int)sizeof inner));
    assert(inner[0] == 0);
    assert(sz_drive_nfields("") == 0);
    assert(sz_drive_parse_int("42") == 42);
    assert(sz_drive_parse_bool("true") == 1);
    assert(sz_drive_parse_bool("false") == 0);
    assert(!sz_drive_uncons("Some(3)", "None", inner, (int)sizeof inner));
  }

  /* Property.classify dump. */
  {
    char path[] = "/tmp/scuzz-classify-test.txt";
    FILE *f;
    char line[64];
    SzString *nm;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_CLASSIFY_DUMP", path, 1);
    nm = sz_string_from_cstr("square");
    sz_property_classify(nm, 1);
    sz_property_classify(nm, 0);
    sz_release(nm);
    sz_property_classify_flush();
    f = fopen(path, "r");
    assert(f);
    assert(fgets(line, (int)sizeof line, f));
    fclose(f);
    assert(strstr(line, "square 1 1") != NULL);
    unsetenv("SCUZZ_CLASSIFY_DUMP");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
    unlink(path);
  }

  /* Unclaimed State field variation dump. */
  {
    char path[] = "/tmp/scuzz-state-varied-test.txt";
    FILE *f;
    char line[64];
    int saw_drive = 0;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_STATE_VARIED_DUMP", path, 1);
    sz_property_session_reset();
    sz_timeline_set_drive("drive a");
    sz_property_session_step();
    sz_timeline_set_drive("drive b");
    sz_property_session_step();
    sz_property_session_end();
    f = fopen(path, "r");
    assert(f);
    while (fgets(line, (int)sizeof line, f)) {
      if (strstr(line, "drive"))
        saw_drive = 1;
    }
    fclose(f);
    assert(saw_drive);
    unsetenv("SCUZZ_STATE_VARIED_DUMP");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
    sz_property_session_reset();
    unlink(path);
  }

  /* Session always / eventually thunks. */
  {
    pid_t pid;
    SzString *nm;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    sz_property_session_reset();
    nm = sz_string_from_cstr("visible");
    sz_property_always_register(nm, (void *)session_ok);
    sz_release(nm);
    assert(sz_property_session_armed());
    sz_property_session_step();
    sz_property_session_end();
    sz_property_session_reset();
    assert(!sz_property_session_armed());
    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      setenv("SCUZZ_TESTRT", "1", 1);
      sz_testrt_oracles_refresh();
      nm = sz_string_from_cstr("visible");
      sz_property_always_register(nm, (void *)session_fail);
      sz_release(nm);
      sz_property_session_step();
      sz_property_session_end();
      _exit(0);
    }
    assert(wait_aborted(pid));
    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      setenv("SCUZZ_TESTRT", "1", 1);
      sz_testrt_oracles_refresh();
      nm = sz_string_from_cstr("shown");
      sz_property_eventually_register(nm, (void *)session_fail);
      sz_release(nm);
      sz_property_session_step();
      sz_property_session_end();
      _exit(0);
    }
    assert(wait_aborted(pid));
    nm = sz_string_from_cstr("shown");
    sz_property_eventually_register(nm, (void *)session_ok);
    sz_release(nm);
    sz_property_session_step();
    sz_property_session_end();
    sz_property_session_reset();
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* Response claims: trigger latch, per-run end check, campaign record. */
  {
    pid_t pid;
    SzString *nm;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    /* Trigger never fires: vacuous pass. */
    sz_property_session_reset();
    nm = sz_string_from_cstr("response:button:ghost:text:x");
    sz_property_response_register(nm, (void *)session_fail,
                                  (void *)session_fail);
    sz_release(nm);
    assert(sz_property_session_armed());
    sz_property_session_step();
    sz_property_session_end();
    sz_property_session_reset();
    /* Trigger fires, response holds: clean end, name recorded. */
    {
      char path[] = "/tmp/scuzz-response-test.txt";
      FILE *f;
      char buf[256];
      int found = 0;
      setenv("SCUZZ_SOMETIMES_DUMP", path, 1);
      nm = sz_string_from_cstr("response:button:+1:text:count = 1");
      sz_property_response_register(nm, (void *)session_ok,
                                    (void *)session_ok);
      sz_release(nm);
      sz_property_session_step();
      sz_property_session_end();
      sz_property_sometimes_flush();
      sz_property_session_reset();
      f = fopen(path, "r");
      assert(f);
      while (fgets(buf, (int)sizeof buf, f)) {
        if (strstr(buf, "response:button:+1:text:count = 1"))
          found = 1;
      }
      fclose(f);
      assert(found);
      unsetenv("SCUZZ_SOMETIMES_DUMP");
      unlink(path);
    }
    /* Trigger fires, response never holds: end aborts. */
    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      setenv("SCUZZ_TESTRT", "1", 1);
      sz_testrt_oracles_refresh();
      sz_property_session_reset();
      nm = sz_string_from_cstr("response:button:+1:text:changed");
      sz_property_response_register(nm, (void *)session_ok,
                                    (void *)session_fail);
      sz_release(nm);
      sz_property_session_step();
      sz_property_session_end();
      _exit(0);
    }
    assert(wait_aborted(pid));
    /* Last-hit stash query. */
    nm = sz_string_from_cstr("+1");
    assert(sz_property_last_hit_has(nm) == 0);
    sz_property_stash_last_hit("button:+1");
    assert(sz_property_last_hit_has(nm) == 1);
    sz_release(nm);
    nm = sz_string_from_cstr("reset");
    assert(sz_property_last_hit_has(nm) == 0);
    sz_release(nm);
    sz_property_stash_last_hit(NULL);
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* Timeline => Verdict session claims judge at session_end. */
  {
    pid_t pid;
    int fds[2];
    char child_err[4096];
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    sz_property_session_reset();
    sz_verify_register("countOk", verify_len_ok);
    sz_verify_register("kitCombo", verify_kit_combo);
    for (int i = 0; i < 70; i++)
      sz_verify_register("moreClaims", verify_len_ok);
    assert(sz_property_session_armed());
    sz_property_session_step();
    sz_property_session_end();
    sz_property_session_reset();
    /* Invalid verdict: report carries claim name, state index, and why. */
    assert(pipe(fds) == 0);
    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      dup2(fds[1], STDERR_FILENO);
      close(fds[0]);
      close(fds[1]);
      setenv("SCUZZ_TESTRT", "1", 1);
      sz_testrt_oracles_refresh();
      sz_property_session_reset();
      for (int i = 0; i < 70; i++)
        sz_verify_register("moreClaims", verify_len_ok);
      sz_verify_register("countOk", verify_never);
      sz_property_session_step();
      sz_property_session_end();
      _exit(0);
    }
    close(fds[1]);
    read_fd_all(fds[0], child_err, sizeof child_err);
    close(fds[0]);
    assert(wait_aborted(pid));
    assert(strstr(child_err,
                  "claim countOk rejected at state 0: never holds") != NULL);
    /* Verdict.every surfaces the first failing state index. */
    assert(pipe(fds) == 0);
    fflush(NULL);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      dup2(fds[1], STDERR_FILENO);
      close(fds[0]);
      close(fds[1]);
      setenv("SCUZZ_TESTRT", "1", 1);
      sz_testrt_oracles_refresh();
      sz_property_session_reset();
      sz_verify_register("secondFails", verify_every_second);
      sz_property_session_step();
      sz_property_session_step();
      sz_property_session_end();
      _exit(0);
    }
    close(fds[1]);
    read_fd_all(fds[0], child_err, sizeof child_err);
    close(fds[0]);
    assert(wait_aborted(pid));
    assert(strstr(child_err, "claim secondFails rejected at state 1: "
                             "predicate false at this state") != NULL);
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
  }

  /* Timeline dump header carries the schema version. */
  {
    const char *path = "/tmp/scuzz_test_io_timeline.dump";
    char *dump;
    remove(path);
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_TIMELINE_DUMP", path, 1);
    sz_property_session_reset();
    sz_property_session_step();
    sz_property_session_step();
    sz_property_session_end();
    sz_property_session_reset();
    dump = slurp_path(path);
    assert(dump);
    assert(strncmp(dump, "# timeline v=3 n=2\n", 19) == 0);
    assert(strstr(dump, "effects:\n") != NULL);
    assert(strstr(dump, "fibers:\n") != NULL);
    assert(strstr(dump, "fault:\n") != NULL);
    free(dump);
    unsetenv("SCUZZ_TIMELINE_DUMP");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
    remove(path);
  }

  /* File load preserves the captured timeline. */
  {
    const char *path = "/tmp/scuzz_test_io_tl_load.dump";
    void *tl;
    SzString *needle;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_TIMELINE_DUMP", path, 1);
    sz_property_session_reset();
    sz_property_stash_a11y("button:+1");
    sz_property_stash_last_hit("button:+1");
    sz_timeline_set_drive("drive plusN 0");
    sz_property_session_step();
    sz_property_stash_a11y("text:count = 1");
    sz_property_session_step();
    sz_property_session_end();
    sz_property_session_reset();
    unsetenv("SCUZZ_TIMELINE_DUMP");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
    tl = sz_timeline_load(path);
    assert(tl);
    assert(sz_timeline_len(tl) == 2);
    needle = sz_string_from_cstr("button:+1");
    assert(sz_timeline_a11y_has(tl, 0, needle) == 1);
    assert(sz_timeline_last_hit_has(tl, 0, needle) == 1);
    sz_release(needle);
    needle = sz_string_from_cstr("text:count = 1");
    assert(sz_timeline_a11y_has(tl, 1, needle) == 1);
    assert(sz_timeline_a11y_has(tl, 0, needle) == 0);
    sz_release(needle);
    sz_timeline_free(tl);
    remove(path);
  }

  /* A hit is one state. The last-hit level stays on the next state. */
  {
    const char *path = "/tmp/scuzz_test_io_tl_hit.dump";
    void *tl;
    SzString *needle;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_TIMELINE_DUMP", path, 1);
    sz_property_session_reset();
    sz_property_stash_last_hit("button:+1");
    sz_property_note_hit("button:+1");
    sz_property_session_step();
    sz_property_stash_last_hit("button:+1");
    sz_property_session_step();
    sz_property_session_end();
    sz_property_session_reset();
    unsetenv("SCUZZ_TIMELINE_DUMP");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
    tl = sz_timeline_load(path);
    assert(tl);
    assert(sz_timeline_len(tl) == 2);
    needle = sz_string_from_cstr("button:+1");
    assert(sz_timeline_hit(tl, 0, needle) == 1);
    assert(sz_timeline_last_hit_has(tl, 0, needle) == 1);
    assert(sz_timeline_hit(tl, 1, needle) == 0);
    assert(sz_timeline_last_hit_has(tl, 1, needle) == 1);
    {
      SzString *hit_path = sz_string_from_bytes("\n", 1);
      SzString *file_path = sz_string_from_cstr("notes.txt");
      assert(sz_timeline_file_text_is(tl, 0, hit_path, needle) == 1);
      assert(sz_timeline_file_text_is(tl, 1, hit_path, needle) == 0);
      assert(sz_timeline_file_text_is(tl, 0, file_path, needle) == 0);
      sz_release(hit_path);
      sz_release(file_path);
    }
    sz_release(needle);
    sz_timeline_free(tl);
    remove(path);
  }

  /* Effect log, fiber census, and fault context round-trip on a timeline dump. */
  {
    const char *path = "/tmp/scuzz_test_io_tl_obs.dump";
    void *tl;
    SzString *needle;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_TIMELINE_DUMP", path, 1);
    sz_testrt_install();
    sz_property_session_reset();
    sz_io_unsafe_run(sz_clock_monotonic());
    sz_timeline_set_drive("drive obs");
    sz_property_session_step();
    sz_property_session_end();
    sz_property_session_reset();
    unsetenv("SCUZZ_TIMELINE_DUMP");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
    sz_testrt_reset();
    tl = sz_timeline_load(path);
    assert(tl);
    assert(sz_timeline_len(tl) == 1);
    needle = sz_string_from_cstr("Clock.monotonic");
    assert(sz_timeline_effect_has(tl, 0, needle) == 1);
    sz_release(needle);
    needle = sz_string_from_cstr("drive obs");
    assert(sz_timeline_drive_has(tl, 0, needle) == 1);
    sz_release(needle);
    needle = sz_string_from_cstr("kind=none");
    assert(sz_timeline_fault_kind_has(tl, 0, needle) == 1);
    sz_release(needle);
    assert(sz_timeline_effect_count(tl, 0) >= 1);
    assert(sz_timeline_fiber_live(tl, 0) >= 0);
    assert(sz_timeline_fiber_ready(tl, 0) >= 0);
    assert(sz_timeline_fiber_parked(tl, 0) >= 0);
    assert(sz_timeline_fiber_done(tl, 0) >= 0);
    assert(sz_timeline_fault_n(tl, 0) == 0);
    assert(sz_timeline_checkpoint(tl, 0) == 1);
    sz_timeline_free(tl);
    remove(path);
  }

  /* Checkpoint flags persist. Compact drops non-checkpoint states. Replay
   * restores the nearest checkpoint. */
  {
    const char *path = "/tmp/scuzz_test_io_tl_ckpt.dump";
    void *tl;
    SzString *needle;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_TIMELINE_DUMP", path, 1);
    setenv("SCUZZ_TIMELINE_CHECKPOINT", "2", 1);
    sz_property_session_reset();
    sz_property_stash_a11y("s0");
    sz_property_session_step();
    sz_property_stash_a11y("s1");
    sz_property_session_step();
    sz_property_stash_a11y("s2");
    sz_property_session_step();
    sz_property_stash_a11y("s3");
    sz_property_session_step();
    sz_timeline_replay_from(1);
    assert(sz_timeline_replaying());
    needle = sz_string_from_cstr("s0");
    assert(sz_property_a11y_has(needle) == 1);
    sz_release(needle);
    sz_property_session_end();
    sz_property_session_reset();
    unsetenv("SCUZZ_TIMELINE_DUMP");
    unsetenv("SCUZZ_TIMELINE_CHECKPOINT");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
    tl = sz_timeline_load(path);
    assert(tl);
    assert(sz_timeline_len(tl) == 4);
    assert(sz_timeline_checkpoint(tl, 0) == 1);
    assert(sz_timeline_checkpoint(tl, 1) == 0);
    assert(sz_timeline_checkpoint(tl, 2) == 1);
    assert(sz_timeline_checkpoint(tl, 3) == 0);
    assert(sz_timeline_nearest_checkpoint(tl, 1) == 0);
    assert(sz_timeline_nearest_checkpoint(tl, 2) == 2);
    needle = sz_string_from_cstr("s1");
    assert(sz_timeline_a11y_has(tl, 1, needle) == 1);
    sz_release(needle);
    sz_timeline_compact_loaded(tl);
    assert(sz_timeline_len(tl) == 2);
    assert(sz_timeline_checkpoint(tl, 0) == 1);
    assert(sz_timeline_checkpoint(tl, 1) == 1);
    needle = sz_string_from_cstr("s0");
    assert(sz_timeline_a11y_has(tl, 0, needle) == 1);
    sz_release(needle);
    needle = sz_string_from_cstr("s2");
    assert(sz_timeline_a11y_has(tl, 1, needle) == 1);
    sz_release(needle);
    sz_timeline_free(tl);
    remove(path);
  }

  /* Compact-before-dump keeps only checkpoint states. */
  {
    const char *path = "/tmp/scuzz_test_io_tl_compact.dump";
    void *tl;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_TIMELINE_DUMP", path, 1);
    setenv("SCUZZ_TIMELINE_CHECKPOINT", "2", 1);
    setenv("SCUZZ_TIMELINE_COMPACT", "1", 1);
    sz_property_session_reset();
    sz_property_stash_a11y("c0");
    sz_property_session_step();
    sz_property_stash_a11y("c1");
    sz_property_session_step();
    sz_property_stash_a11y("c2");
    sz_property_session_step();
    sz_property_session_end();
    sz_property_session_reset();
    unsetenv("SCUZZ_TIMELINE_DUMP");
    unsetenv("SCUZZ_TIMELINE_CHECKPOINT");
    unsetenv("SCUZZ_TIMELINE_COMPACT");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
    tl = sz_timeline_load(path);
    assert(tl);
    assert(sz_timeline_len(tl) == 2);
    assert(sz_timeline_checkpoint(tl, 0) == 1);
    assert(sz_timeline_checkpoint(tl, 1) == 1);
    sz_timeline_free(tl);
    remove(path);
  }

  /* The loader reads signal arrays and rejects unsupported timeline headers. */
  {
    const char *path = "/tmp/scuzz_test_io_tl_sig.dump";
    void *tl;
    SzString *needle;
    write_text(path, "# timeline v=3 n=1\n--- 0\nlast_hit:\n\ndrive:\ndrive "
                     "x\nsignals:\n[{\"id\":0,\"type\":\"int\",\"name\":\"count\",\"value\":7},"
                     "{\"id\":1,\"type\":\"list\",\"name\":\"items\",\"value\":[\"a\",\"b\"]},"
                     "{\"id\":2,\"type\":\"list\",\"name\":\"tasks\",\"value\":[1,2,3]}]\na11y:\nbutton:+1\n");
    tl = sz_timeline_load(path);
    assert(tl);
    assert(sz_timeline_len(tl) == 1);
    needle = sz_string_from_cstr("count");
    assert(sz_timeline_signal_int(tl, 0, needle) == 7);
    sz_release(needle);
    needle = sz_string_from_cstr("items");
    assert(sz_timeline_signal_list_len(tl, 0, needle) == 2);
    sz_release(needle);
    needle = sz_string_from_cstr("tasks");
    assert(sz_timeline_signal_list_len(tl, 0, needle) == 3);
    sz_release(needle);
    /* A missing name panics (see test_property_missing_signal_panics). */
    needle = sz_string_from_cstr("button:+1");
    assert(sz_timeline_a11y_has(tl, 0, needle) == 1);
    sz_release(needle);
    sz_timeline_free(tl);
    write_text(path, "# timeline v=3 n=1\n--- 0\nlast_hit:\n\ndrive:\n\n"
                     "signals:\n[{\"id\":1,\"type\":\"list\",\"name\":\"q\",\"value\":[\"a\\\"b\",\"a\\nb\"]},"
                     "{\"id\":2,\"type\":\"str\",\"name\":\"draft\",\"value\":\"a\\\"b\"}]\na11y:\n\n");
    tl = sz_timeline_load(path);
    assert(tl);
    needle = sz_string_from_cstr("q");
    assert(sz_timeline_signal_list_len(tl, 0, needle) == 2);
    sz_release(needle);
    needle = sz_string_from_cstr("draft");
    {
      SzString *want = sz_string_from_cstr("a\"b");
      assert(sz_timeline_signal_str_has(tl, 0, needle, want) == 1);
      sz_release(want);
    }
    sz_release(needle);
    sz_timeline_free(tl);
    write_text(path, "# timeline v=3 n=1\n--- 0\nlast_hit:\n\ndrive:\n\n"
                     "signals:\n[{\"id\":2,\"type\":\"str\",\"name\":\"draft\",\"value\":\"\"}]\na11y:\n\n");
    tl = sz_timeline_load(path);
    assert(tl);
    needle = sz_string_from_cstr("draft");
    {
      SzString *want = sz_string_from_cstr("");
      assert(sz_timeline_signal_str_has(tl, 0, needle, want) == 1);
      sz_release(want);
      want = sz_string_from_cstr("x");
      assert(sz_timeline_signal_str_has(tl, 0, needle, want) == 0);
      sz_release(want);
    }
    sz_release(needle);
    sz_timeline_free(tl);
    write_text(path, "# timeline v=4 n=0\n");
    assert(sz_timeline_load(path) == NULL);
    write_text(path, "nonsense\n");
    assert(sz_timeline_load(path) == NULL);
    assert(sz_timeline_load("/tmp/scuzz_no_such_timeline_dump.txt") == NULL);
    remove(path);
  }

  /* Verdict.alwaysHas / Verdict.afterHit fold a11y and last-hit fields. */
  {
    const char *path = "/tmp/scuzz_test_io_tl_vfold.dump";
    void *tl;
    SzString *hit;
    SzString *needle;
    SzVerdict *v;
    write_text(path, "# timeline v=3 n=2\n--- 0\nlast_hit:\n\ndrive:\n\n"
                     "signals:\n\na11y:\nbutton:+1\n--- 1\nlast_hit:\n"
                     "button:+1\ndrive:\n\nsignals:\n\na11y:\nbutton:+1\n"
                     "text:count = 1\n");
    tl = sz_timeline_load(path);
    assert(tl);
    assert(sz_timeline_len(tl) == 2);
    needle = sz_string_from_cstr("button:+1");
    v = sz_verdict_always_has(tl, needle);
    assert(v->valid);
    sz_release(needle);
    needle = sz_string_from_cstr("text:count = 1");
    v = sz_verdict_always_has(tl, needle);
    assert(!v->valid);
    assert(v->index == 0);
    hit = sz_string_from_cstr("button:+1");
    v = sz_verdict_after_hit(tl, hit, needle);
    assert(v->valid);
    sz_release(needle);
    needle = sz_string_from_cstr("text:count = 2");
    v = sz_verdict_after_hit(tl, hit, needle);
    assert(!v->valid);
    assert(v->index == 1);
    sz_release(needle);
    sz_release(hit);
    /* No hit at all stays valid. Campaign dump records vacuous. */
    {
      const char *trig = "/tmp/scuzz_test_io_tl_vacuous.trigger";
      FILE *f;
      char buf[256];
      int vacuous = 0;
      unlink(trig);
      setenv("SCUZZ_TRIGGER_DUMP", trig, 1);
      hit = sz_string_from_cstr("button:-1");
      needle = sz_string_from_cstr("text:anything");
      v = sz_verdict_after_hit(tl, hit, needle);
      assert(v->valid);
      f = fopen(trig, "r");
      assert(f);
      while (fgets(buf, (int)sizeof buf, f)) {
        if (strstr(buf, "claim\tbutton:-1\tvacuous"))
          vacuous = 1;
      }
      fclose(f);
      assert(vacuous);
      unsetenv("SCUZZ_TRIGGER_DUMP");
      unlink(trig);
      sz_release(needle);
      sz_release(hit);
    }
    sz_timeline_free(tl);
    remove(path);
  }

  /* Verdict.onHit / Verdict.stepEvery fold consecutive-state relations. */
  {
    const char *path = "/tmp/scuzz_test_io_tl_edge.dump";
    void *tl;
    SzString *hit;
    SzVerdict *v;
    write_text(path, "# timeline v=3 n=3\n--- 0\nlast_hit:\n\ndrive:\n\n"
                     "signals:\n[{\"id\":0,\"type\":\"int\",\"name\":\"count\",\"value\":0}]\na11y:\n--- 1\nlast_hit:\n"
                     "button:+1\ndrive:\n\nsignals:\n[{\"id\":0,\"type\":\"int\",\"name\":\"count\",\"value\":1}]\na11y:\n"
                     "--- 2\nlast_hit:\nbutton:+1\ndrive:\n\nsignals:\n"
                     "[{\"id\":0,\"type\":\"int\",\"name\":\"count\",\"value\":1}]\na11y:\n");
    tl = sz_timeline_load(path);
    assert(tl);
    hit = sz_string_from_cstr("button:+1");
    {
      const char *trig = "/tmp/scuzz_test_io_tl_onhit.trigger";
      FILE *f;
      char buf[256];
      int fired = 0;
      unlink(trig);
      setenv("SCUZZ_TRIGGER_DUMP", trig, 1);
      v = sz_verdict_on_hit(tl, hit, (void *)verify_pred_true, NULL);
      assert(v->valid);
      f = fopen(trig, "r");
      assert(f);
      while (fgets(buf, (int)sizeof buf, f)) {
        if (strstr(buf, "claim\tbutton:+1\ttriggered"))
          fired = 1;
      }
      fclose(f);
      assert(fired);
      unsetenv("SCUZZ_TRIGGER_DUMP");
      unlink(trig);
    }
    v = sz_verdict_step_every(tl, (void *)verify_pred_true, NULL);
    assert(v->valid);
    sz_release(hit);
    sz_timeline_free(tl);
    remove(path);
  }

  /* Relation claims judge a pair of dumps in judge mode. */
  {
    const char *a = "/tmp/scuzz_test_io_rel_a.dump";
    const char *b = "/tmp/scuzz_test_io_rel_b.dump";
    write_text(a, "# timeline v=3 n=1\n--- 0\nlast_hit:\n\ndrive:\ndrive "
                  "x\nsignals:\n[{\"id\":0,\"type\":\"int\",\"name\":\"count\",\"value\":1}]\na11y:\n");
    write_text(b, "# timeline v=3 n=1\n--- 0\nlast_hit:\n\ndrive:\ndrive "
                  "x\nsignals:\n[{\"id\":0,\"type\":\"int\",\"name\":\"count\",\"value\":1}]\na11y:\n");
    sz_property_session_reset();
    sz_verify_register_rel("sameFinal", rel_final_int_eq);
    assert(sz_judge_rel_main(
               "/tmp/scuzz_test_io_rel_a.dump,/tmp/scuzz_test_io_rel_b.dump") ==
           0);
    write_text(b, "# timeline v=3 n=1\n--- 0\nlast_hit:\n\ndrive:\ndrive "
                  "x\nsignals:\n[{\"id\":0,\"type\":\"int\",\"name\":\"count\",\"value\":2}]\na11y:\n");
    assert(sz_judge_rel_main(
               "/tmp/scuzz_test_io_rel_a.dump,/tmp/scuzz_test_io_rel_b.dump") ==
           1);
    /* No relation claims registered: note, clean exit. */
    sz_property_session_reset();
    assert(sz_judge_rel_main(
               "/tmp/scuzz_test_io_rel_a.dump,/tmp/scuzz_test_io_rel_b.dump") ==
           0);
    /* Missing dump is a judge error. */
    assert(sz_judge_rel_main("/tmp/scuzz_test_io_rel_a.dump,/tmp/"
                             "scuzz_no_such_b.dump") == 2);
    remove(a);
    remove(b);
  }

  /* Omitted effects, fibers, and fault blocks mean empty observations. */
  {
    const char *path = "/tmp/scuzz_test_io_tl_obs.dump";
    void *tl;
    SzString *needle;
    write_text(path, "# timeline v=3 n=1\n--- 0\nlast_hit:\n\ndrive:\ndrive "
                     "x\nsignals:\n[{\"id\":0,\"type\":\"int\",\"name\":\"\",\"value\":1}]\na11y:\nbutton:+1\neffects:\n"
                     "fs.write n=7\nfibers:\nready=1 parked=2\nfault:\n"
                     "kind=fs n=1 mode=fail\n");
    tl = sz_timeline_load(path);
    assert(tl);
    assert(sz_timeline_len(tl) == 1);
    needle = sz_string_from_cstr("button:+1");
    assert(sz_timeline_a11y_has(tl, 0, needle) == 1);
    sz_release(needle);
    needle = sz_string_from_cstr("fs.write");
    assert(sz_timeline_effect_has(tl, 0, needle) == 1);
    assert(sz_timeline_a11y_has(tl, 0, needle) == 0);
    sz_release(needle);
    assert(sz_timeline_fiber_ready(tl, 0) == 1);
    assert(sz_timeline_fiber_parked(tl, 0) == 2);
    needle = sz_string_from_cstr("kind=fs");
    assert(sz_timeline_fault_kind_has(tl, 0, needle) == 1);
    sz_release(needle);
    sz_timeline_free(tl);
    write_text(path, "# timeline v=3 n=1\n--- 0\nlast_hit:\n\ndrive:\ndrive "
                     "x\nsignals:\n[{\"id\":0,\"type\":\"int\",\"name\":\"\",\"value\":1}]\na11y:\nbutton:+1\n");
    tl = sz_timeline_load(path);
    assert(tl);
    needle = sz_string_from_cstr("fs.write");
    assert(sz_timeline_effect_has(tl, 0, needle) == 0);
    sz_release(needle);
    assert(sz_timeline_fiber_ready(tl, 0) == 0);
    assert(sz_timeline_fiber_parked(tl, 0) == 0);
    sz_timeline_free(tl);
    remove(path);
  }

  /* IO-only session_end pushes a terminal state when the effect log is pending. */
  {
    const char *path = "/tmp/scuzz_test_io_tl_pending.dump";
    void *tl;
    SzString *needle;
    setenv("SCUZZ_TESTRT", "1", 1);
    sz_testrt_oracles_refresh();
    setenv("SCUZZ_TIMELINE_DUMP", path, 1);
    sz_property_session_reset();
    sz_effect_log("fs.write n=7");
    sz_property_session_end();
    sz_property_session_reset();
    unsetenv("SCUZZ_TIMELINE_DUMP");
    unsetenv("SCUZZ_TESTRT");
    sz_testrt_oracles_refresh();
    tl = sz_timeline_load(path);
    assert(tl);
    assert(sz_timeline_len(tl) == 1);
    needle = sz_string_from_cstr("fs.write n=7");
    assert(sz_timeline_effect_has(tl, 0, needle) == 1);
    sz_release(needle);
    needle = sz_string_from_cstr("kind=none");
    assert(sz_timeline_fault_kind_has(tl, 0, needle) == 1);
    sz_release(needle);
    assert(sz_timeline_fiber_ready(tl, 0) == 0);
    assert(sz_timeline_fiber_parked(tl, 0) == 0);
    sz_timeline_free(tl);
    remove(path);
  }

  {
    size_t base_bytes, base_count, live_bytes, live_count;
    sz_alloc_stats(&base_bytes, &base_count);
    void *payload = sz_box_i64(37);
    SzError *err = sz_error_value(payload);
    SzIo *failed = sz_io_fail(err);
    SzIo *recovered = sz_io_handle_value(failed, recover_value, payload);
    SzIoResult result = sz_io_unsafe_run(recovered);
    assert(result.ok);
    assert(sz_unbox_i64(result.value) == 37);
    sz_release(result.value);
    sz_release(recovered);
    SzIo *forked = sz_fiber_fork(failed);
    SzIo *joined = sz_io_flatmap(forked, fiber_join_cont, NULL);
    recovered = sz_io_handle_value(joined, recover_value, payload);
    result = sz_io_unsafe_run(recovered);
    assert(result.ok);
    assert(sz_unbox_i64(result.value) == 37);
    sz_release(result.value);
    sz_release(recovered);
    sz_release(joined);
    sz_release(forked);
    sz_release(failed);
    sz_release(err);
    sz_release(payload);
    sz_alloc_stats(&live_bytes, &live_count);
    assert(live_count == base_count && live_bytes == base_bytes);
  }

  {
    const char *path = "/tmp/scuzz_test_coverage.txt";
    char text[128] = {0};
    FILE *file;
    remove(path);
    setenv("SCUZZ_COVERAGE_DUMP", path, 1);
    sz_coverage_env_refresh();
    sz_panic_push_src("Main.scuzz:1:5");
    sz_panic_pop_src();
    sz_panic_push_src("Main.scuzz:1:5");
    sz_panic_pop_src();
    unsetenv("SCUZZ_COVERAGE_DUMP");
    sz_coverage_env_refresh();
    file = fopen(path, "r");
    assert(file);
    assert(fread(text, 1, sizeof(text) - 1, file) == strlen("Main.scuzz:1:5\n"));
    assert(!strcmp(text, "Main.scuzz:1:5\n"));
    fclose(file);
    remove(path);
  }

  {
    /* One buffer, three keys. The second text is a new site. The third
     * repeats the first and adds no line. */
    const char *path = "/tmp/scuzz_test_coverage_key.txt";
    char buf[64];
    char text[128] = {0};
    FILE *file;
    remove(path);
    setenv("SCUZZ_COVERAGE_DUMP", path, 1);
    sz_coverage_env_refresh();
    strcpy(buf, "Flow.scuzz:1:1@1#t");
    sz_coverage_hit_key(buf);
    strcpy(buf, "Flow.scuzz:2:2@2#e");
    sz_coverage_hit_key(buf);
    strcpy(buf, "Flow.scuzz:1:1@1#t");
    sz_coverage_hit_key(buf);
    unsetenv("SCUZZ_COVERAGE_DUMP");
    sz_coverage_env_refresh();
    file = fopen(path, "r");
    assert(file);
    assert(fread(text, 1, sizeof(text) - 1, file) ==
           strlen("Flow.scuzz:1:1@1#t\nFlow.scuzz:2:2@2#e\n"));
    assert(!strcmp(text, "Flow.scuzz:1:1@1#t\nFlow.scuzz:2:2@2#e\n"));
    fclose(file);
    remove(path);
  }

  {
    /* Both coverage paths share text identity across bucket collisions. */
    enum { count = 4097 };
    const char *path = "/tmp/scuzz_test_coverage_shared.txt";
    char (*names)[64] = malloc(count * sizeof(*names));
    char (*aliases)[64] = malloc(count * sizeof(*aliases));
    char text[80];
    FILE *file;
    int i;
    assert(names && aliases);
    remove(path);
    setenv("SCUZZ_COVERAGE_DUMP", path, 1);
    sz_coverage_env_refresh();
    for (i = 0; i < count; i++) {
      snprintf(names[i], sizeof(names[i]), "Shared.scuzz:%d:1", i);
      strcpy(aliases[i], names[i]);
      if (i % 2)
        sz_coverage_hit(names[i]);
      else
        sz_coverage_hit_key(names[i]);
      sz_coverage_hit_key(aliases[i]);
      sz_coverage_hit(aliases[i]);
      sz_coverage_hit(names[i]);
    }
    sz_coverage_env_refresh();
    file = fopen(path, "r");
    assert(file);
    for (i = 0; i < count; i++) {
      assert(fgets(text, sizeof(text), file));
      assert(strlen(text) == strlen(names[i]) + 1);
      assert(!strncmp(text, names[i], strlen(names[i])));
      assert(text[strlen(names[i])] == '\n');
    }
    assert(!fgets(text, sizeof(text), file));
    fclose(file);
    remove(path);
    sz_coverage_hit_key(names[0]);
    sz_coverage_hit(names[0]);
    unsetenv("SCUZZ_COVERAGE_DUMP");
    sz_coverage_env_refresh();
    file = fopen(path, "r");
    assert(file && fgets(text, sizeof(text), file));
    assert(!strcmp(text, "Shared.scuzz:0:1\n"));
    assert(!fgets(text, sizeof(text), file));
    fclose(file);
    remove(path);
    free(names);
    free(aliases);
  }

  test_encodings();
  test_deferred_completion();
  test_pick_names();
  test_long_replay();
  test_long_probe_request();
  test_driver_growth();
  test_fuzz_probe_closures();
  test_comparison_distances();
  test_file_timeline();
  puts("runtime io tests ok");
  return 0;
}
