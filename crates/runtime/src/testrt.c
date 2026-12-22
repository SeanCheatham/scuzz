#define _POSIX_C_SOURCE 200809L
#include "scuzz_rt.h"
#include "scuzz_ui.h"
#include "rt_util.h"
#include "net_transport.h"
#include "ui_script.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* TestRuntime: install / reset fake interpreters. */

void sz_testrt_clock_reset_live(void);
void sz_testrt_random_reset_live(void);
static void sz_testrt_fs_reset_live(void);
static void sz_testrt_net_reset_live(void);
static void sz_testrt_net_install(void);
static void fake_sock_reset(void);

/* --- mem FS -------------------------------------------------------------- */

typedef struct MemNode {
  char *path; /* normalized, no trailing slash (except root "") */
  int is_dir;
  char *data;
  size_t len;
  struct MemNode *next;
} MemNode;

static int g_fs_fake = 0;
static MemNode *g_fs = NULL;

static void sz_testrt_fs_reset_live(void) {
  MemNode *n = g_fs;
  while (n) {
    MemNode *next = n->next;
    sz_free(n->path);
    sz_free(n->data);
    sz_free(n);
    n = next;
  }
  g_fs = NULL;
  g_fs_fake = 0;
}

static void sz_testrt_fs_install(void) {
  sz_testrt_fs_reset_live();
  g_fs_fake = 1;
  /* Root directory exists. */
  {
    MemNode *root = (MemNode *)sz_alloc(sizeof(MemNode));
    root->path = (char *)sz_alloc(1);
    root->path[0] = '\0';
    root->is_dir = 1;
    root->data = NULL;
    root->len = 0;
    root->next = NULL;
    g_fs = root;
  }
}

int sz_testrt_fs_is_fake(void) { return g_fs_fake; }

static char *canon_path(const char *p);

static MemNode *fs_find(const char *path) {
  MemNode *n;
  for (n = g_fs; n; n = n->next) {
    if (strcmp(n->path, path) == 0)
      return n;
  }
  return NULL;
}

static MemNode *fs_ensure_dir(const char *path) {
  MemNode *n = fs_find(path);
  if (n)
    return n->is_dir ? n : NULL;
  n = (MemNode *)sz_alloc(sizeof(MemNode));
  n->path = (char *)sz_alloc(strlen(path) + 1);
  memcpy(n->path, path, strlen(path) + 1);
  n->is_dir = 1;
  n->data = NULL;
  n->len = 0;
  n->next = g_fs;
  g_fs = n;
  return n;
}

static int parent_path(const char *path, char *out, size_t out_sz) {
  const char *slash = strrchr(path, '/');
  size_t n;
  if (!slash) {
    if (out_sz < 1)
      return 0;
    out[0] = '\0';
    return 1;
  }
  n = (size_t)(slash - path);
  if (n + 1 > out_sz)
    return 0;
  memcpy(out, path, n);
  out[n] = '\0';
  return 1;
}

typedef struct {
  int is_err;
  union {
    SzError *err;
    void *ok;
  } as;
} BoxResult;

/* DELAY wraps `r` in PURE (extra retain at run). Drop that retain here. */
static SzIo *unwrap_box(void *value, void *env) {
  (void)env;
  BoxResult *r = (BoxResult *)value;
  if (!r)
    return sz_io_fail_cstr("TestRuntime: null result");
  if (r->is_err) {
    SzError *err = r->as.err;
    r->as.err = NULL;
    sz_release(r);
    return fail_drop(err);
  }
  {
    void *ok = r->as.ok;
    r->as.ok = NULL;
    sz_release(r);
    return pure_drop(ok);
  }
}

/* Fault plan: SCUZZ_FAULT_KIND + SCUZZ_FAULT_N + SCUZZ_FAULT_MODE, else
 * SCUZZ_FAULT_SEED. Seed 0 / unset is no fault. Seed k>0 decodes as
 * phase=(k-1)/144, base=(k-1)%144, kind=(base%3)+1,
 * mode=((base/3)%3), n=(((base/3)/3)%16)+1.
 * Phase bit 0 faults every later call. Phase bit 1 discards an Fs.write
 * and keeps the previous file. Phase bit 2 reports an error after replacement.
 * Seeds 1..144 stay one call. SCUZZ_FAULT_STORM, SCUZZ_FAULT_PARTIAL,
 * and SCUZZ_FAULT_AFTER set these bits for an explicit fault kind. */
static int g_fault_kind;
static int g_fault_mode;
static int g_fault_n;
static int g_fault_seed;
static int g_fault_storm;
static int g_fault_partial;
static int g_fault_after;
static int g_fault_count_fs;
static int g_fault_count_net;
static int g_fault_count_queue;
static const char *g_fault_fail_msg;
static int g_idle_have;
static size_t g_idle_bytes;
static size_t g_idle_count;
static int g_heap_have;
static size_t g_heap_bytes;
static size_t g_heap_count;
static uint64_t g_heap_rc;
static int g_sess_have;
static size_t g_sess_bytes;
static size_t g_sess_count;
static uint64_t g_sess_rc;
static int g_skip_orphan_cancel;
static int g_skip_unstepped_ensure;

static int fault_kind_from_name(const char *s) {
  if (!s || !s[0])
    return 0;
  if (strcmp(s, "fs") == 0)
    return SZ_FAULT_FS;
  if (strcmp(s, "net") == 0)
    return SZ_FAULT_NET;
  if (strcmp(s, "queue") == 0)
    return SZ_FAULT_QUEUE;
  return 0;
}

static int fault_mode_from_name(const char *s) {
  if (!s || !s[0])
    return SZ_FAULT_FAIL;
  if (strcmp(s, "drop") == 0)
    return SZ_FAULT_DROP;
  if (strcmp(s, "corrupt") == 0)
    return SZ_FAULT_CORRUPT;
  return SZ_FAULT_FAIL;
}

static int env_is_1(const char *name) {
  const char *s = getenv(name);
  return s && s[0] == '1';
}

static void fault_decode_seed(int seed) {
  int idx;
  int base;
  int rest;
  int phase;
  g_fault_storm = 0;
  g_fault_partial = 0;
  g_fault_after = 0;
  if (seed <= 0) {
    g_fault_kind = 0;
    g_fault_mode = SZ_FAULT_FAIL;
    g_fault_n = 0;
    g_fault_seed = 0;
    return;
  }
  g_fault_seed = seed;
  idx = seed - 1;
  phase = idx / 144;
  base = idx % 144;
  g_fault_kind = (base % 3) + 1;
  rest = base / 3;
  g_fault_mode = rest % 3;
  g_fault_n = (rest / 3) % 16 + 1;
  g_fault_storm = (phase % 2) == 1;
  g_fault_partial = ((phase / 2) % 2) == 1;
  g_fault_after = ((phase / 4) % 2) == 1;
}

static void fault_arm_from_env(void) {
  const char *kind;
  const char *n_s;
  const char *seed_s;
  g_fault_kind = 0;
  g_fault_mode = SZ_FAULT_FAIL;
  g_fault_n = 0;
  g_fault_seed = 0;
  g_fault_storm = 0;
  g_fault_partial = 0;
  g_fault_after = 0;
  g_fault_count_fs = 0;
  g_fault_count_net = 0;
  g_fault_count_queue = 0;
  g_fault_fail_msg = NULL;
  g_idle_have = 0;
  g_idle_bytes = 0;
  g_idle_count = 0;
  kind = getenv("SCUZZ_FAULT_KIND");
  n_s = getenv("SCUZZ_FAULT_N");
  seed_s = getenv("SCUZZ_FAULT_SEED");
  if (kind && kind[0]) {
    g_fault_kind = fault_kind_from_name(kind);
    g_fault_n = n_s && n_s[0] ? atoi(n_s) : 1;
    if (g_fault_n < 1)
      g_fault_n = 1;
    g_fault_mode = fault_mode_from_name(getenv("SCUZZ_FAULT_MODE"));
    g_fault_storm = env_is_1("SCUZZ_FAULT_STORM");
    g_fault_partial = env_is_1("SCUZZ_FAULT_PARTIAL");
    g_fault_after = env_is_1("SCUZZ_FAULT_AFTER");
    g_fault_seed = 0;
    return;
  }
  if (seed_s && strncmp(seed_s, "fs:", 3) == 0) {
    const char *plan = seed_s + 3;
    char *end;
    long call;
    if (strncmp(plan, "fail:", 5) == 0) {
      plan += 5;
    } else if (strncmp(plan, "partial:", 8) == 0) {
      g_fault_partial = 1;
      plan += 8;
    } else if (strncmp(plan, "after:", 6) == 0) {
      g_fault_after = 1;
      plan += 6;
    } else {
      sz_panic("invalid filesystem fault plan mode");
    }
    errno = 0;
    call = strtol(plan, &end, 10);
    if (errno || end == plan || *end || plan[0] < '0' || plan[0] > '9' || call < 1 || call > INT_MAX)
      sz_panic("invalid filesystem fault plan call");
    g_fault_kind = SZ_FAULT_FS;
    g_fault_mode = SZ_FAULT_FAIL;
    g_fault_n = (int)call;
  } else if (seed_s && seed_s[0]) {
    fault_decode_seed(atoi(seed_s));
  }
}

static int g_fault_hold;
static void *g_scenario_setup;
static SzIo *g_scenario_setup_io;
static void *g_scenario_ctx;

void sz_testrt_fault_hold(void) { g_fault_hold = 1; }

void sz_testrt_fault_release(void) { g_fault_hold = 0; }

void sz_scenario_register_setup(void *fn) { g_scenario_setup = fn; }

SzIo *sz_fuzz_setup(SzIo *setup) {
  sz_retain(setup);
  sz_release(g_scenario_setup_io);
  g_scenario_setup_io = setup;
  return sz_io_pure(NULL);
}

void *sz_scenario_context(void) { return g_scenario_ctx; }

void sz_scenario_run_setup(void) {
  SzIo *io;
  SzIoResult r;
  if (!g_scenario_setup && !g_scenario_setup_io)
    return;
  sz_sched_set_pick_name("setup");
  if (g_scenario_setup_io) {
    io = g_scenario_setup_io;
    sz_retain(io);
  } else {
    io = ((SzIo * (*)(void)) g_scenario_setup)();
  }
  r = sz_io_unsafe_run(io);
  if (!r.ok) {
    sz_property_reject_error(r.error);
    fprintf(stderr, "scuzz: scenario setup failed: %s\n",
            r.error ? sz_string_cstr(r.error->message) : "unknown");
    sz_panic("scenario setup failed");
  }
  g_scenario_ctx = r.value;
  if (g_scenario_ctx)
    sz_retain(g_scenario_ctx);
  sz_timeline_set_drive("setup");
  {
    /* UI first paint records this drive. An empty view is not a workload
     * state. IO drive scripts have no paint, so they snapshot now. */
    const char *ui = getenv("SCUZZ_UI_RUNTIME");
    const char *ds = getenv("SCUZZ_DRIVE_SCRIPT");
    if ((ds && ds[0]) || !(ui && ui[0]))
      sz_property_session_step();
  }
}

int sz_testrt_fault_tick(int kind) {
  int *c;
  if (g_fault_hold || !g_fault_kind || g_fault_n <= 0 || kind != g_fault_kind)
    return 0;
  if (kind == SZ_FAULT_FS)
    c = &g_fault_count_fs;
  else if (kind == SZ_FAULT_NET)
    c = &g_fault_count_net;
  else if (kind == SZ_FAULT_QUEUE)
    c = &g_fault_count_queue;
  else
    return 0;
  *c += 1;
  if (g_fault_storm)
    return *c >= g_fault_n;
  return *c == g_fault_n;
}

static int sz_testrt_fault_mode(void) { return g_fault_mode; }

void sz_testrt_fault_note(const char *msg) { g_fault_fail_msg = msg; }

const char *sz_testrt_fault_take_msg(void) {
  const char *m = g_fault_fail_msg;
  g_fault_fail_msg = NULL;
  return m;
}

static int g_oracles_armed = -1;
static int g_probe_nested;

/* Cache the armed flag. Production sets SCUZZ_TESTRT at exec. Tests call
 * sz_testrt_oracles_refresh after a setenv or unsetenv. */
int sz_testrt_oracles_armed(void) {
  if (g_oracles_armed < 0) {
    const char *tr = getenv("SCUZZ_TESTRT");
    g_oracles_armed = tr && tr[0] == '1';
  }
  return g_oracles_armed;
}

/* The tombstone oracle pairs releases in the compiled binary. A nested probe
 * (the evaluator inside a running program) frees toolchain strings per step;
 * tombstones there hold every one, so the oracle is off for a nested probe. */
int sz_testrt_tomb_armed(void) {
  return !g_probe_nested && sz_testrt_oracles_armed();
}

void sz_testrt_oracles_refresh(void) {
  g_oracles_armed = -1;
}

void sz_testrt_ui_idle_snapshot(void) {
  sz_alloc_stats(&g_idle_bytes, &g_idle_count);
  g_idle_have = 1;
}

void sz_testrt_ui_idle_reset(void) {
  g_idle_have = 0;
}

void sz_testrt_ui_idle_check(void) {
  size_t b = 0;
  size_t c = 0;
  if (!sz_testrt_oracles_armed() || !g_idle_have)
    return;
  sz_alloc_stats(&b, &c);
  if (c > g_idle_count || b > g_idle_bytes) {
    fprintf(stderr,
            "scuzz: leak: heap grew across idle UI loop (count %zu -> %zu, "
            "bytes %zu -> %zu)\n",
            g_idle_count, c, g_idle_bytes, b);
    sz_panic("leak: heap grew across idle UI loop");
  }
}

static void baseline_fail(const char *kind, size_t base_c, size_t c,
                          size_t base_b, size_t b, uint64_t base_rc,
                          uint64_t rc) {
  if (c > base_c || b > base_b) {
    fprintf(stderr,
            "scuzz: heap baseline: %s grew (count %zu -> %zu, bytes %zu -> "
            "%zu)\n",
            kind, base_c, c, base_b, b);
    sz_panic("heap baseline: live heap grew");
  }
  if (rc > base_rc) {
    fprintf(stderr,
            "scuzz: unpaired acquire: leftover retain (%s rc %llu -> %llu)\n",
            kind, (unsigned long long)base_rc, (unsigned long long)rc);
    sz_panic("unpaired acquire: leftover retain");
  }
}

void sz_testrt_heap_baseline_snapshot(void) {
  if (!sz_testrt_oracles_armed())
    return;
  sz_alloc_stats(&g_heap_bytes, &g_heap_count);
  g_heap_rc = sz_alloc_rc_sum();
  g_heap_have = 1;
}

void sz_testrt_heap_baseline_check(void) {
  size_t b = 0;
  size_t c = 0;
  uint64_t rc;
  if (!sz_testrt_oracles_armed() || !g_heap_have)
    return;
  sz_alloc_stats(&b, &c);
  rc = sz_alloc_rc_sum();
  baseline_fail("process", g_heap_count, c, g_heap_bytes, b, g_heap_rc, rc);
}

void sz_testrt_session_baseline_snapshot(void) {
  if (!sz_testrt_oracles_armed())
    return;
  sz_alloc_stats(&g_sess_bytes, &g_sess_count);
  g_sess_rc = sz_alloc_rc_sum();
  g_sess_have = 1;
}

void sz_testrt_session_baseline_check(void) {
  size_t b = 0;
  size_t c = 0;
  uint64_t rc;
  if (!sz_testrt_oracles_armed() || !g_sess_have)
    return;
  sz_alloc_stats(&b, &c);
  rc = sz_alloc_rc_sum();
  /* Session teardown: block-count or retain-sum growth is a leak. Byte
   * drift from replaced state is not. The idle-pump oracle keeps bytes
   * strict when no events run. */
  if (c > g_sess_count) {
    fprintf(stderr,
            "scuzz: heap baseline: session leaked blocks (count %zu -> %zu, "
            "bytes %zu -> %zu)\n",
            g_sess_count, c, g_sess_bytes, b);
    sz_panic("heap baseline: session leaked live blocks");
  }
  if (rc > g_sess_rc) {
    fprintf(stderr,
            "scuzz: unpaired acquire: leftover retain (session rc %llu -> "
            "%llu)\n",
            (unsigned long long)g_sess_rc, (unsigned long long)rc);
    sz_panic("unpaired acquire: leftover retain");
  }
}

void sz_testrt_plant_skip_orphan_cancel(void) { g_skip_orphan_cancel = 1; }

void sz_testrt_plant_skip_unstepped_ensure(void) {
  g_skip_unstepped_ensure = 1;
}

int sz_testrt_skip_orphan_cancel(void) { return g_skip_orphan_cancel; }

int sz_testrt_skip_unstepped_ensure(void) { return g_skip_unstepped_ensure; }

void sz_effect_log(const char *line) {
  sz_timeline_log_cstr(line ? line : "", "");
}

static void fs_log(const char *op, const char *path) {
  char buf[48];
  snprintf(buf, sizeof buf, "Fs.%s", op);
  sz_timeline_log_cstr(buf, path ? path : "");
}

static int fs_fault(BoxResult *r) {
  if (!sz_testrt_fault_tick(SZ_FAULT_FS))
    return 0;
  r->is_err = 1;
  r->as.err = sz_error_new(2, "Fs: injected fault");
  return 1;
}

static SzIo *testrt_fs_bind(SzString *path, SzThunk thunk) {
  return fm_drop(delay_pair(thunk, path, NULL), unwrap_box, NULL);
}

static void *mem_read(void *env) {
  SzPair *pack = (SzPair *)env;
  SzString *path_s = pack_path(pack);
  BoxResult *r = (BoxResult *)rc_box_zero(sizeof(BoxResult));
  char *path;
  MemNode *n;
  sz_timeline_log_cstr("Fs.read", path_s ? sz_string_cstr(path_s) : "");
  if (fs_fault(r))
    return r;
  path = canon_path(sz_string_cstr(path_s));
  if (!path) {
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.read: path too deep (mem)");
    goto done;
  }
  n = fs_find(path);
  sz_free(path);
  if (!n || n->is_dir) {
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.read: not found (mem)");
    goto done;
  }
  r->is_err = 0;
  r->as.ok = sz_string_from_bytes(n->data ? n->data : "", n->len);
done:
  return r;
}

SzIo *sz_testrt_fs_read(SzString *path) {
  return testrt_fs_bind(path, mem_read);
}

static void *mem_write(void *env) {
  SzPair *pack = (SzPair *)env;
  SzString *path_s = (SzString *)pack->left;
  SzString *contents = (SzString *)pack->right;
  BoxResult *r = (BoxResult *)rc_box_zero(sizeof(BoxResult));
  char *path;
  char parent[1024];
  MemNode *n;
  SzString *c = contents ? contents : NULL;
  int after = 0;
  sz_timeline_log_cstr("Fs.write", path_s ? sz_string_cstr(path_s) : "");
  if (sz_testrt_fault_tick(SZ_FAULT_FS)) {
    if (g_fault_after) {
      after = 1;
    } else if (g_fault_partial) {
      size_t full = contents && contents->len > 0 ? contents->len : 0;
      size_t keep = full / 2;
      char *prefix = (char *)sz_alloc(keep + 1);
      if (keep && contents && contents->data)
        memcpy(prefix, contents->data, keep);
      prefix[keep] = '\0';
      sz_free(prefix);
      sz_timeline_log_cstr("Fs.partial", path_s ? sz_string_cstr(path_s) : "");
      r->is_err = 1;
      r->as.err = sz_error_new(2, "Fs: partial write");
      return r;
    } else {
      r->is_err = 1;
      r->as.err = sz_error_new(2, "Fs: injected fault");
      return r;
    }
  }
  path = canon_path(sz_string_cstr(path_s));
  if (!path) {
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.write: path too deep (mem)");
    goto done;
  }
  c = contents ? contents : sz_string_from_cstr("");

  if (!parent_path(path, parent, sizeof parent)) {
    sz_free(path);
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.write: path too long (mem)");
    goto done;
  }
  if (parent[0] != '\0') {
    MemNode *pnode = fs_find(parent);
    if (!pnode) {
      char msg[2048 + 64];
      snprintf(msg, sizeof msg, "Fs.write: no parent (mem): %s", path);
      sz_free(path);
      r->is_err = 1;
      r->as.err = sz_error_new(2, msg);
      goto done;
    }
    if (!pnode->is_dir) {
      sz_free(path);
      r->is_err = 1;
      r->as.err = sz_error_new(2, "Fs.write: parent is file (mem)");
      goto done;
    }
  }

  n = fs_find(path);
  if (n && n->is_dir) {
    sz_free(path);
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.write: is a directory (mem)");
    goto done;
  }
  if (!n) {
    n = (MemNode *)sz_alloc(sizeof(MemNode));
    n->path = path;
    n->is_dir = 0;
    n->data = NULL;
    n->len = 0;
    n->next = g_fs;
    g_fs = n;
  } else {
    sz_free(path);
    sz_free(n->data);
    n->data = NULL;
    n->len = 0;
  }
  n->len = c->len;
  n->data = (char *)sz_alloc(c->len + 1);
  if (c->len)
    memcpy(n->data, c->data, c->len);
  n->data[c->len] = '\0';
  if (after) {
    sz_timeline_log_cstr("Fs.after", sz_string_cstr(path_s));
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs: error after replacement");
    goto done;
  }
  r->is_err = 0;
  r->as.ok = NULL;
done:
  if (!contents)
    sz_release(c);
  return r;
}

SzIo *sz_testrt_fs_write(SzString *path, SzString *contents) {
  return fm_drop(delay_pair(mem_write, path, contents), unwrap_box, NULL);
}

static int is_direct_child(const char *dir, const char *child) {
  size_t dlen = strlen(dir);
  const char *rest;
  if (dlen == 0) {
    rest = child;
  } else {
    if (strncmp(child, dir, dlen) != 0 || child[dlen] != '/')
      return 0;
    rest = child + dlen + 1;
  }
  return rest[0] != '\0' && strchr(rest, '/') == NULL;
}

static void *mem_list(void *env) {
  SzPair *pack = (SzPair *)env;
  SzString *path_s = pack_path(pack);
  BoxResult *r = (BoxResult *)rc_box_zero(sizeof(BoxResult));
  char *path;
  MemNode *dir;
  MemNode *n;
  SzList *acc;
  fs_log("list", path_s ? sz_string_cstr(path_s) : "");
  if (fs_fault(r))
    return r;
  path = canon_path(sz_string_cstr(path_s));
  if (!path) {
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.list: path too deep (mem)");
    goto done;
  }
  dir = fs_find(path);

  if (!dir || !dir->is_dir) {
    sz_free(path);
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.list: not a directory (mem)");
    goto done;
  }
  acc = sz_list_nil();
  for (n = g_fs; n; n = n->next) {
    if (n == dir)
      continue;
    if (is_direct_child(path, n->path)) {
      const char *base = strrchr(n->path, '/');
      base = base ? base + 1 : n->path;
      {
        SzString *s = sz_string_from_cstr(base);
        void *flag = sz_box_i64(n->is_dir ? 1 : 0);
        SzPair *ent = sz_pair_new(s, flag);
        SzList *old = acc;
        acc = sz_list_cons(ent, old);
        sz_release(s);
        sz_release(flag);
        sz_release(ent);
        sz_release(old);
      }
    }
  }
  sz_free(path);
  r->is_err = 0;
  {
    SzList *rev = sz_list_reverse(acc);
    sz_release(acc);
    r->as.ok = rev;
  }
done:
  return r;
}

SzIo *sz_testrt_fs_list(SzString *path) {
  return testrt_fs_bind(path, mem_list);
}

static void *mem_exists(void *env) {
  SzPair *pack = (SzPair *)env;
  SzString *path_s = pack_path(pack);
  BoxResult *r = (BoxResult *)rc_box_zero(sizeof(BoxResult));
  char *path;
  MemNode *n;
  fs_log("exists", path_s ? sz_string_cstr(path_s) : "");
  if (fs_fault(r))
    return r;
  path = canon_path(sz_string_cstr(path_s));
  if (!path) {
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.exists: path too deep (mem)");
    goto done;
  }
  n = fs_find(path);
  sz_free(path);
  r->is_err = 0;
  r->as.ok = sz_box_i64(n ? 1 : 0);
done:
  return r;
}

SzIo *sz_testrt_fs_exists(SzString *path) {
  return testrt_fs_bind(path, mem_exists);
}

static int is_self_or_under(const char *dir, const char *path) {
  size_t dlen = strlen(dir);
  if (strcmp(dir, path) == 0)
    return 1;
  if (dlen == 0)
    return path[0] != '\0';
  return strncmp(path, dir, dlen) == 0 && path[dlen] == '/';
}

static int is_under(const char *dir, const char *child) {
  size_t dlen = strlen(dir);
  if (dlen == 0)
    return child[0] != '\0';
  return strncmp(child, dir, dlen) == 0 && child[dlen] == '/';
}

static void mem_free_node(MemNode *n) {
  sz_free(n->path);
  sz_free(n->data);
  sz_free(n);
}

static void *mem_delete(void *env) {
  SzPair *pack = (SzPair *)env;
  SzString *path_s = pack_path(pack);
  BoxResult *r = (BoxResult *)rc_box_zero(sizeof(BoxResult));
  char *path;
  MemNode *n;
  MemNode **pp;
  fs_log("delete", path_s ? sz_string_cstr(path_s) : "");
  if (fs_fault(r))
    return r;
  path = canon_path(sz_string_cstr(path_s));
  if (!path) {
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.delete: path too deep (mem)");
    goto done;
  }
  if (!path[0] || (path[0] == '/' && path[1] == '\0')) {
    sz_free(path);
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.delete: refused root (mem)");
    goto done;
  }
  n = fs_find(path);
  if (!n) {
    sz_free(path);
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.delete: not found (mem)");
    goto done;
  }
  pp = &g_fs;
  while (*pp) {
    MemNode *cur = *pp;
    if (is_self_or_under(path, cur->path)) {
      *pp = cur->next;
      mem_free_node(cur);
    } else {
      pp = &cur->next;
    }
  }
  sz_free(path);
  r->is_err = 0;
  r->as.ok = NULL;
done:
  return r;
}

SzIo *sz_testrt_fs_delete(SzString *path) {
  return testrt_fs_bind(path, mem_delete);
}

static void *mem_rename(void *env) {
  SzPair *pack = (SzPair *)env;
  SzString *from_s = pack ? (SzString *)pack->left : NULL;
  SzString *to_s = pack ? (SzString *)pack->right : NULL;
  BoxResult *r = (BoxResult *)rc_box_zero(sizeof(BoxResult));
  char *from;
  char *to;
  char parent[1024];
  MemNode *src;
  MemNode *n;
  size_t from_len;
  fs_log("rename", from_s ? sz_string_cstr(from_s) : "");
  if (fs_fault(r))
    return r;
  from = canon_path(sz_string_cstr(from_s));
  to = canon_path(sz_string_cstr(to_s));
  if (!from || !to) {
    sz_free(from);
    sz_free(to);
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.rename: path too deep (mem)");
    goto done;
  }
  if (!from[0] || !to[0] || (from[0] == '/' && from[1] == '\0') ||
      (to[0] == '/' && to[1] == '\0')) {
    sz_free(from);
    sz_free(to);
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.rename: refused root (mem)");
    goto done;
  }
  src = fs_find(from);
  if (!src) {
    sz_free(from);
    sz_free(to);
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.rename: not found (mem)");
    goto done;
  }
  if (fs_find(to)) {
    sz_free(from);
    sz_free(to);
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.rename: dest exists (mem)");
    goto done;
  }
  if (!parent_path(to, parent, sizeof parent)) {
    sz_free(from);
    sz_free(to);
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.rename: path too long (mem)");
    goto done;
  }
  if (parent[0] != '\0') {
    MemNode *pnode = fs_find(parent);
    if (!pnode || !pnode->is_dir) {
      sz_free(from);
      sz_free(to);
      r->is_err = 1;
      r->as.err = sz_error_new(2, "Fs.rename: no parent (mem)");
      goto done;
    }
  }
  if (src->is_dir && is_under(from, to)) {
    sz_free(from);
    sz_free(to);
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.rename: into self (mem)");
    goto done;
  }
  from_len = strlen(from);
  for (n = g_fs; n; n = n->next) {
    char *np;
    size_t suffix_len;
    if (!is_self_or_under(from, n->path))
      continue;
    suffix_len = strlen(n->path) - from_len;
    np = (char *)sz_alloc(strlen(to) + suffix_len + 1);
    memcpy(np, to, strlen(to));
    memcpy(np + strlen(to), n->path + from_len, suffix_len + 1);
    sz_free(n->path);
    n->path = np;
  }
  sz_free(from);
  sz_free(to);
  r->is_err = 0;
  r->as.ok = NULL;
done:
  return r;
}

SzIo *sz_testrt_fs_rename(SzString *from, SzString *to) {
  return fm_drop(delay_pair(mem_rename, from, to), unwrap_box, NULL);
}

static void *mem_walk(void *env) {
  SzPair *pack = (SzPair *)env;
  SzString *path_s = pack_path(pack);
  BoxResult *r = (BoxResult *)rc_box_zero(sizeof(BoxResult));
  char *path;
  MemNode *dir;
  MemNode *n;
  SzList *acc;
  size_t dlen;
  fs_log("walk", path_s ? sz_string_cstr(path_s) : "");
  if (fs_fault(r))
    return r;
  path = canon_path(sz_string_cstr(path_s));
  if (!path) {
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.walk: path too deep (mem)");
    goto done;
  }
  dir = fs_find(path);
  if (!dir || !dir->is_dir) {
    sz_free(path);
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.walk: not a directory (mem)");
    goto done;
  }
  acc = sz_list_nil();
  dlen = strlen(path);
  for (n = g_fs; n; n = n->next) {
    const char *rel;
    if (n == dir)
      continue;
    if (!is_under(path, n->path))
      continue;
    rel = dlen == 0 ? n->path : n->path + dlen + 1;
    {
      SzString *s = sz_string_from_cstr(rel);
      void *flag = sz_box_i64(n->is_dir ? 1 : 0);
      SzPair *ent = sz_pair_new(s, flag);
      SzList *old = acc;
      acc = sz_list_cons(ent, old);
      sz_release(s);
      sz_release(flag);
      sz_release(ent);
      sz_release(old);
    }
  }
  sz_free(path);
  r->is_err = 0;
  {
    SzList *rev = sz_list_reverse(acc);
    sz_release(acc);
    r->as.ok = rev;
  }
done:
  return r;
}

SzIo *sz_testrt_fs_walk(SzString *path) {
  return testrt_fs_bind(path, mem_walk);
}

static void *mem_mkdirs(void *env) {
  SzPair *pack = (SzPair *)env;
  SzString *path_s = pack_path(pack);
  BoxResult *r = (BoxResult *)rc_box_zero(sizeof(BoxResult));
  char *path;
  char tmp[1024];
  size_t len;
  size_t i;
  fs_log("mkdirs", path_s ? sz_string_cstr(path_s) : "");
  if (fs_fault(r))
    return r;
  path = canon_path(sz_string_cstr(path_s));
  if (!path) {
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.mkdirs: path too deep (mem)");
    goto done;
  }
  len = strlen(path);

  if (len == 0) {
    sz_free(path);
    r->is_err = 0;
    r->as.ok = NULL;
    goto done;
  }
  if (len >= sizeof tmp) {
    sz_free(path);
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.mkdirs: path too long (mem)");
    goto done;
  }
  memcpy(tmp, path, len + 1);
  for (i = 1; i < len; i++) {
    if (tmp[i] == '/') {
      tmp[i] = '\0';
      if (!fs_ensure_dir(tmp)) {
        sz_free(path);
        r->is_err = 1;
        r->as.err = sz_error_new(2, "Fs.mkdirs: path component is file (mem)");
        goto done;
      }
      tmp[i] = '/';
    }
  }
  if (!fs_ensure_dir(path)) {
    sz_free(path);
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.mkdirs: path is file (mem)");
    goto done;
  }
  sz_free(path);
  r->is_err = 0;
  r->as.ok = NULL;
done:
  return r;
}

SzIo *sz_testrt_fs_mkdirs(SzString *path) {
  return testrt_fs_bind(path, mem_mkdirs);
}

static char *canon_path(const char *p) {
  char *parts[256];
  size_t nparts = 0;
  size_t i = 0;
  int abs = 0;
  char *out;
  size_t out_len = 1;
  if (!p)
    p = "";
  if (p[0] == '/')
    abs = 1;
  while (p[i]) {
    size_t start = i;
    while (p[i] && p[i] != '/')
      i++;
    if (i > start) {
      size_t n = i - start;
      if (n == 1 && p[start] == '.') {
        /* skip "." */
      } else if (n == 2 && p[start] == '.' && p[start + 1] == '.') {
        /* .. past the virtual root stays at root. */
        if (nparts > 0) {
          sz_free(parts[nparts - 1]);
          nparts--;
        }
      } else if (nparts < 256) {
        char *seg = (char *)sz_alloc(n + 1);
        memcpy(seg, p + start, n);
        seg[n] = '\0';
        parts[nparts++] = seg;
      } else {
        size_t k;
        for (k = 0; k < nparts; k++)
          sz_free(parts[k]);
        return NULL;
      }
    }
    if (p[i] == '/')
      i++;
  }
  for (i = 0; i < nparts; i++)
    out_len += strlen(parts[i]) + 1;
  out = (char *)sz_alloc(out_len + 2);
  out[0] = '\0';
  if (abs && nparts > 0)
    strcat(out, "/");
  for (i = 0; i < nparts; i++) {
    if (i > 0)
      strcat(out, "/");
    strcat(out, parts[i]);
    sz_free(parts[i]);
  }
  return out;
}

static void *mem_canonicalize(void *env) {
  SzPair *pack = (SzPair *)env;
  SzString *path_s = pack_path(pack);
  BoxResult *r = (BoxResult *)rc_box_zero(sizeof(BoxResult));
  char *path;
  MemNode *n;
  fs_log("canonicalize", path_s ? sz_string_cstr(path_s) : "");
  if (fs_fault(r))
    return r;
  path = canon_path(sz_string_cstr(path_s));
  if (!path) {
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.canonicalize: path too deep (mem)");
    goto done;
  }
  n = fs_find(path);
  if (!n) {
    /* Allow canonicalize of a missing leaf if the parent exists as a dir.
       Match common realpath failure modes loosely: need an exact mem node. */
    r->is_err = 1;
    r->as.err = sz_error_new(2, "Fs.canonicalize: not found (mem)");
    sz_free(path);
    goto done;
  }
  r->is_err = 0;
  r->as.ok = sz_string_from_cstr(path);
  sz_free(path);
done:
  return r;
}

SzIo *sz_testrt_fs_canonicalize(SzString *path) {
  return testrt_fs_bind(path, mem_canonicalize);
}

/* --- stub network -------------------------------------------------------- */

typedef struct NetStub {
  char *url;
  char *body;
  struct NetStub *next;
} NetStub;

typedef struct VReqNode {
  SzPair *vreq; /* (path, Deferred*|NULL) */
  struct VReqNode *next;
} VReqNode;

typedef struct PortBox {
  int64_t port;
  VReqNode *head;
  VReqNode *tail;
  SzDeferred *accept_wait;
  struct PortBox *next;
} PortBox;

static int g_net_fake = 0;
static NetStub *g_stubs = NULL;
static PortBox *g_ports = NULL;
enum { NET_REQ_CAP = 16 };
typedef struct InjReq {
  char *method;
  char *path;
  char *body;
} InjReq;
static InjReq g_req[NET_REQ_CAP];
static int g_req_n = 0;
static char *g_last_serve_body = NULL;

static void net_req_clear(void) {
  int i;
  for (i = 0; i < g_req_n; i++) {
    sz_free(g_req[i].method);
    sz_free(g_req[i].path);
    sz_free(g_req[i].body);
    g_req[i].method = NULL;
    g_req[i].path = NULL;
    g_req[i].body = NULL;
  }
  g_req_n = 0;
}

static void net_req_push3(const char *method, const char *path, const char *body) {
  if (g_req_n >= NET_REQ_CAP)
    sz_panic("Net: too many injected requests");
  if (!method || !method[0])
    method = "GET";
  if (!path || !path[0])
    path = "/";
  if (!body)
    body = "";
  g_req[g_req_n].method = sz_strdup(method);
  g_req[g_req_n].path = sz_strdup(path);
  g_req[g_req_n].body = sz_strdup(body);
  g_req_n++;
}

static SzPair *pack_http_tuple(const char *path, const char *method,
                              SzMap *headers, const char *body) {
  SzString *ps = sz_string_from_cstr(path ? path : "/");
  SzString *ms = sz_string_from_cstr(method ? method : "GET");
  SzString *bs = sz_string_from_cstr(body ? body : "");
  SzPair *payload = sz_pair_new(headers, bs);
  SzPair *inner = sz_pair_new(ms, payload);
  sz_release(payload);
  SzPair *outer = sz_pair_new(ps, inner);
  sz_release(ps);
  sz_release(ms);
  sz_release(bs);
  sz_release(inner);
  return outer;
}

static int host_eq_ci(const char *a, const char *b) {
  if (!a || !b)
    return 0;
  while (*a && *b) {
    unsigned char ca = (unsigned char)*a;
    unsigned char cb = (unsigned char)*b;
    if (ca >= 'A' && ca <= 'Z')
      ca = (unsigned char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z')
      cb = (unsigned char)(cb - 'A' + 'a');
    if (ca != cb)
      return 0;
    a++;
    b++;
  }
  return *a == 0 && *b == 0;
}

int sz_testrt_net_parse_loopback(const char *url, int64_t *port, char *path,
                                size_t path_cap) {
  char host[256];
  int parsed_port, is_v6, tls;
  if (sz_net_parse_http_url(url, host, sizeof host, path, path_cap,
                            &parsed_port, &is_v6, &tls) != 1)
    return 0;
  if (!host_eq_ci(host, "127.0.0.1") && !host_eq_ci(host, "localhost") &&
      !host_eq_ci(host, "::1"))
    return 0;
  if (port)
    *port = parsed_port;
  return 1;
}

static PortBox *mailbox_find(int64_t port) {
  PortBox *b;
  for (b = g_ports; b; b = b->next) {
    if (b->port == port)
      return b;
  }
  return NULL;
}

static PortBox *mailbox_get(int64_t port) {
  PortBox *b = mailbox_find(port);
  if (b)
    return b;
  b = (PortBox *)sz_alloc(sizeof(PortBox));
  memset(b, 0, sizeof(PortBox));
  b->port = port;
  b->next = g_ports;
  g_ports = b;
  return b;
}

static int mailbox_len(const PortBox *b) {
  const VReqNode *n;
  int c = 0;
  if (!b)
    return 0;
  for (n = b->head; n; n = n->next)
    c++;
  return c;
}

static int mailbox_len_all(void) {
  PortBox *b;
  int c = 0;
  for (b = g_ports; b; b = b->next)
    c += mailbox_len(b);
  return c;
}

static void mailbox_push(PortBox *b, SzPair *vreq) {
  VReqNode *n = (VReqNode *)sz_alloc(sizeof(VReqNode));
  n->vreq = vreq;
  n->next = NULL;
  if (b->tail)
    b->tail->next = n;
  else
    b->head = n;
  b->tail = n;
}

static SzPair *mailbox_pop(PortBox *b) {
  VReqNode *n;
  SzPair *vreq;
  if (!b || !b->head)
    return NULL;
  n = b->head;
  b->head = n->next;
  if (!b->head)
    b->tail = NULL;
  vreq = n->vreq;
  sz_free(n);
  return vreq;
}

static void mailbox_fail_nodes(PortBox *b, SzError *err) {
  VReqNode *n;
  if (!b)
    return;
  n = b->head;
  b->head = NULL;
  b->tail = NULL;
  while (n) {
    VReqNode *next = n->next;
    SzPair *vreq = n->vreq;
    SzDeferred *d = vreq ? (SzDeferred *)vreq->right : NULL;
    if (d)
      sz_deferred_fail_now(d, err);
    sz_release(vreq);
    sz_free(n);
    n = next;
  }
}

static void mailbox_reset_all(void) {
  PortBox *b = g_ports;
  SzError *err = sz_error_new(6, "Net: TestRuntime reset");
  while (b) {
    PortBox *next = b->next;
    mailbox_fail_nodes(b, err);
    if (b->accept_wait) {
      sz_release(b->accept_wait);
      b->accept_wait = NULL;
    }
    sz_free(b);
    b = next;
  }
  g_ports = NULL;
  sz_release(err);
}

static void net_clear_serve(void) {
  net_req_clear();
  mailbox_reset_all();
  sz_free(g_last_serve_body);
  g_last_serve_body = NULL;
}

static void sz_testrt_net_reset_live(void) {
  NetStub *s = g_stubs;
  while (s) {
    NetStub *n = s->next;
    sz_free(s->url);
    sz_free(s->body);
    sz_free(s);
    s = n;
  }
  g_stubs = NULL;
  net_clear_serve();
  fake_sock_reset();
  g_net_fake = 0;
}

void sz_testrt_net_inject_request(const char *path) {
  sz_testrt_net_inject_http("GET", path, "");
}

void sz_testrt_net_queue_request(const char *path) {
  sz_testrt_net_queue_http("GET", path, "");
}

void sz_testrt_net_inject_http(const char *method, const char *path,
                              const char *body) {
  if (!g_net_fake)
    sz_testrt_net_install();
  net_req_clear();
  net_req_push3(method, path, body);
}

void sz_testrt_net_queue_http(const char *method, const char *path,
                             const char *body) {
  if (!g_net_fake)
    sz_testrt_net_install();
  net_req_push3(method, path, body);
}

int sz_testrt_net_serve_pending(void) { return g_req_n + mailbox_len_all(); }

char *sz_testrt_net_pop_request(void) {
  char *p;
  int i;
  if (g_req_n <= 0)
    return NULL;
  p = g_req[0].path;
  g_req[0].path = NULL;
  sz_free(g_req[0].method);
  sz_free(g_req[0].body);
  for (i = 1; i < g_req_n; i++)
    g_req[i - 1] = g_req[i];
  g_req_n--;
  memset(&g_req[g_req_n], 0, sizeof g_req[g_req_n]);
  return p;
}

static int net_req_pop3(char **method, char **path, char **body) {
  int i;
  if (g_req_n <= 0)
    return 0;
  *method = g_req[0].method;
  *path = g_req[0].path;
  *body = g_req[0].body;
  for (i = 1; i < g_req_n; i++)
    g_req[i - 1] = g_req[i];
  g_req_n--;
  memset(&g_req[g_req_n], 0, sizeof g_req[g_req_n]);
  return 1;
}

void sz_testrt_net_cancel_accept(int64_t port) {
  PortBox *b = mailbox_find(port);
  if (!b || !b->accept_wait)
    return;
  sz_release(b->accept_wait);
  b->accept_wait = NULL;
}

void sz_testrt_net_fail_mailbox(int64_t port, SzError *err) {
  PortBox *b = mailbox_find(port);
  SzError *owned = err;
  if (!owned)
    owned = sz_error_new(6, "Net.serve: cancelled");
  mailbox_fail_nodes(b, owned);
  if (!err)
    sz_release(owned);
}

SzIo *sz_testrt_net_accept(int64_t port) {
  char *method = NULL;
  char *path = NULL;
  char *body = NULL;
  PortBox *b;
  if (net_req_pop3(&method, &path, &body)) {
    SzMap *headers = NULL;
    SzPair *req = pack_http_tuple(path, method, headers, body);
    SzPair *vreq = sz_pair_new(req, NULL);
    sz_free(method);
    sz_free(path);
    sz_free(body);
    sz_release(req);
    return pure_drop(vreq);
  }
  b = mailbox_get(port);
  if (b->head) {
    SzPair *vreq = mailbox_pop(b);
    return pure_drop(vreq);
  }
  {
    SzDeferred *d = sz_deferred_make();
    b->accept_wait = d;
    return sz_deferred_get(d);
  }
}

static SzIo *virtual_http_req(int64_t port, const char *method, const char *path,
                             SzMap *headers, const char *body) {
  SzDeferred *done = sz_deferred_make();
  SzMap *normalized = sz_net_request_headers(headers);
  SzPair *req = pack_http_tuple(path, method, normalized, body);
  sz_release(normalized);
  SzPair *vreq = sz_pair_new(req, done);
  PortBox *b = mailbox_get(port);
  sz_release(req);
  if (b->accept_wait) {
    SzDeferred *w = b->accept_wait;
    b->accept_wait = NULL;
    sz_deferred_complete_now(w, vreq);
    sz_release(w);
    sz_release(vreq);
  } else {
    mailbox_push(b, vreq);
  }
  {
    SzIo *io = sz_deferred_get(done);
    sz_release(done);
    return io;
  }
}

static void sz_testrt_net_install(void) {
  sz_testrt_net_reset_live();
  g_net_fake = 1;
}

int sz_testrt_net_is_fake(void) { return g_net_fake; }

void sz_testrt_net_stub(const char *url, const char *body) {
  NetStub *s;
  const char *u = url ? url : "";
  const char *b = body ? body : "";
  if (!g_net_fake)
    sz_testrt_net_install();
  for (s = g_stubs; s; s = s->next) {
    if (strcmp(s->url, u) == 0) {
      sz_free(s->body);
      s->body = sz_strdup(b);
      return;
    }
  }
  s = (NetStub *)sz_alloc(sizeof(NetStub));
  s->url = sz_strdup(u);
  s->body = sz_strdup(b);
  s->next = g_stubs;
  g_stubs = s;
}

static void *stub_http_req(void *env) {
  SzPair *pack = (SzPair *)env;
  SzString *url_s = pack ? (SzString *)pack->left : NULL;
  SzPair *inner = pack ? (SzPair *)pack->right : NULL;
  const char *method =
      inner && inner->left ? sz_string_cstr((SzString *)inner->left) : "GET";
  const char *op = sz_net_http_op(method);
  BoxResult *r = (BoxResult *)rc_box_zero(sizeof(BoxResult));
  const char *url = sz_string_cstr(url_s);
  NetStub *s;
  char err[96];
  sz_timeline_log_cstr(op, url);
  if (sz_testrt_fault_tick(SZ_FAULT_NET)) {
    int mode = sz_testrt_fault_mode();
    if (mode == SZ_FAULT_CORRUPT) {
      for (s = g_stubs; s; s = s->next) {
        if (strcmp(s->url, url) == 0) {
          size_t n = strlen(s->body);
          char *bad = (char *)sz_alloc(n + 2);
          SzString *body;
          if (n)
            memcpy(bad, s->body, n);
          bad[n] = '!';
          bad[n + 1] = '\0';
          body = sz_string_from_cstr(bad);
          r->is_err = 0;
          r->as.ok = sz_net_http_resp(200, NULL, body);
          sz_release(body);
          sz_free(bad);
          goto done;
        }
      }
    }
    r->is_err = 1;
    snprintf(err, sizeof err, "%s: %s", op,
             mode == SZ_FAULT_DROP ? "stub response dropped" : "injected fault");
    r->as.err = sz_error_new(6, err);
    goto done;
  }
  for (s = g_stubs; s; s = s->next) {
    if (strcmp(s->url, url) == 0) {
      SzString *body = sz_string_from_cstr(s->body);
      r->is_err = 0;
      r->as.ok = sz_net_http_resp(200, NULL, body);
      sz_release(body);
      goto done;
    }
  }
  r->is_err = 1;
  snprintf(err, sizeof err, "%s: no stub for URL", op);
  r->as.err = sz_error_new(6, err);
done:
  return r;
}

static SzIo *after_stub_http(void *value, void *env) {
  BoxResult *r = (BoxResult *)value;
  SzPair *pack = (SzPair *)env;
  SzString *url = pack ? (SzString *)pack->left : NULL;
  SzPair *inner = pack ? (SzPair *)pack->right : NULL;
  if (r && r->is_err && r->as.err) {
    const char *msg = sz_string_cstr(r->as.err->message);
    int64_t port = 0;
    char path[SZ_NET_HTTP_TARGET_CAP];
    if (msg && strstr(msg, "no stub for URL") &&
        sz_testrt_net_parse_loopback(sz_string_cstr(url), &port, path,
                                    sizeof path)) {
      const char *method = inner && inner->left ? sz_string_cstr((SzString *)inner->left) : "GET";
      SzPair *payload = inner ? (SzPair *)inner->right : NULL;
      SzMap *headers = payload ? (SzMap *)payload->left : NULL;
      const char *body = payload && payload->right ? sz_string_cstr((SzString *)payload->right) : "";
      sz_release(r->as.err);
      r->as.err = NULL;
      sz_release(r);
      return virtual_http_req(port, method, path, headers, body);
    }
  }
  return unwrap_box(value, NULL);
}

SzIo *sz_testrt_net_http_req(const char *method, SzString *url, SzMap *headers, SzString *body) {
  SzString *ms;
  SzPair *inner;
  SzPair *pack;
  SzIo *io;
  if (!url)
    sz_panic("sz_testrt_net_http_req(null)");
  ms = sz_string_from_cstr(method ? method : "GET");
  SzPair *payload = sz_pair_new(headers, body);
  inner = sz_pair_new(ms, payload);
  sz_release(payload);
  pack = sz_pair_new(url, inner);
  sz_release(ms);
  sz_release(inner);
  io = fm_drop(sz_io_delay(stub_http_req, pack), after_stub_http, pack);
  sz_release(pack);
  return io;
}

static SzIo *testrt_http_file_written(void *value, void *env) {
  SzPair *pack = (SzPair *)env;
  void *status = pack ? pack->left : NULL;
  SzPair *inner = pack ? (SzPair *)pack->right : NULL;
  SzMap *headers = inner ? (SzMap *)inner->left : NULL;
  SzString *body = inner ? (SzString *)inner->right : NULL;
  void *count;
  SzPair *tail, *result;
  (void)value;
  count = sz_box_i64(body ? sz_string_len(body) : 0);
  tail = sz_pair_new(headers, count);
  result = sz_pair_new(status, tail);
  sz_release(count);
  sz_release(tail);
  return pure_drop(result);
}

static SzIo *testrt_http_file_response(void *value, void *env) {
  SzPair *request = (SzPair *)env;
  SzString *path = request ? (SzString *)request->right : NULL;
  SzPair *response = (SzPair *)value;
  SzPair *parts = response ? (SzPair *)response->right : NULL;
  SzString *body = parts ? (SzString *)parts->right : NULL;
  SzPair *inner;
  SzPair *pack;
  SzIo *io;
  if (!response || !response->left || !parts || !path)
    return sz_io_fail_cstr("Net.httpGetToFile: invalid response");
  inner = sz_pair_new(parts->left, body);
  pack = sz_pair_new(response->left, inner);
  sz_release(inner);
  io = fm_drop(sz_fs_write(path, body), testrt_http_file_written, pack);
  sz_release(pack);
  return io;
}

SzIo *sz_testrt_net_http_get_to_file(SzString *url, SzMap *headers, SzString *path) {
  SzPair *request;
  SzIo *io;
  if (!url || !path)
    sz_panic("sz_testrt_net_http_get_to_file(null)");
  request = sz_pair_new(url, path);
  io = fm_drop(sz_testrt_net_http_req("GET", url, headers, NULL),
               testrt_http_file_response, request);
  sz_release(request);
  return io;
}

const char *sz_testrt_net_last_serve_body(void) {
  return g_last_serve_body ? g_last_serve_body : "";
}

void sz_testrt_net_set_last_serve_body(const char *body) {
  size_t n;
  sz_free(g_last_serve_body);
  g_last_serve_body = NULL;
  if (!body)
    return;
  n = strlen(body);
  g_last_serve_body = (char *)sz_alloc(n + 1);
  memcpy(g_last_serve_body, body, n + 1);
}


enum { FAKE_CAP = 64 };
enum { FK_TCP = 1, FK_LISTEN = 2, FK_UDP = 3 };
enum { FAKE_READ_MAX = 1024u * 1024u };

typedef struct FakeDgram {
  char *host;
  int64_t port;
  char *data;
  size_t len;
  struct FakeDgram *next;
} FakeDgram;

typedef struct FakeSock {
  int id;
  int kind;
  int peer_id;
  int64_t port;
  int closed;
  int used;
  char *buf;
  size_t len;
  size_t cap;
  SzDeferred *read_wait;
  size_t read_want;
  SzDeferred *accept_wait;
  int accept_q[16];
  int accept_n;
  FakeDgram *dgrams;
  FakeDgram *dgrams_tail;
  SzDeferred *recv_wait;
} FakeSock;

typedef struct ConnectPark {
  int64_t port;
  SzDeferred *wait;
  struct ConnectPark *next;
} ConnectPark;

static FakeSock g_fsock[FAKE_CAP];
static int g_next_fid = 1;
static ConnectPark *g_cpark;

static SzString *fake_take(FakeSock *f, size_t n);
static void fake_flush_read(FakeSock *f);

static FakeSock *fake_by_id(int id) {
  int i;
  if (id <= 0)
    return NULL;
  for (i = 0; i < FAKE_CAP; i++) {
    if (g_fsock[i].used && g_fsock[i].id == id)
      return &g_fsock[i];
  }
  return NULL;
}

static FakeSock *fake_listen_port(int64_t port) {
  int i;
  for (i = 0; i < FAKE_CAP; i++) {
    if (g_fsock[i].used && !g_fsock[i].closed && g_fsock[i].kind == FK_LISTEN &&
        g_fsock[i].port == port)
      return &g_fsock[i];
  }
  return NULL;
}

static FakeSock *fake_udp_port(int64_t port) {
  int i;
  for (i = 0; i < FAKE_CAP; i++) {
    if (g_fsock[i].used && !g_fsock[i].closed && g_fsock[i].kind == FK_UDP &&
        g_fsock[i].port == port)
      return &g_fsock[i];
  }
  return NULL;
}

static FakeSock *fake_alloc(int kind, int64_t port) {
  int i;
  for (i = 0; i < FAKE_CAP; i++) {
    if (!g_fsock[i].used) {
      memset(&g_fsock[i], 0, sizeof g_fsock[i]);
      g_fsock[i].used = 1;
      g_fsock[i].id = g_next_fid++;
      g_fsock[i].kind = kind;
      g_fsock[i].port = port;
      return &g_fsock[i];
    }
  }
  return NULL;
}

static SzNetSock *fake_wrap(FakeSock *f) {
  SzNetSock *s = (SzNetSock *)sz_rc_alloc(sizeof(SzNetSock), SZ_RC_NETSOCK);
  s->fd = -1;
  s->fd6 = -1;
  s->kind = f->kind;
  s->fake_id = f->id;
  s->port = f->port;
  return s;
}

static void fake_dgram_free(FakeDgram *d) {
  while (d) {
    FakeDgram *n = d->next;
    sz_free(d->host);
    sz_free(d->data);
    sz_free(d);
    d = n;
  }
}

static void fake_fail_wait(SzDeferred **dp, const char *msg) {
  SzDeferred *d = *dp;
  SzError *err;
  if (!d)
    return;
  *dp = NULL;
  err = sz_error_new(6, msg);
  sz_deferred_fail_now(d, err);
  sz_release(err);
  sz_release(d);
}

static void fake_slot_clear(FakeSock *f) {
  int i;
  if (!f || !f->used)
    return;
  fake_fail_wait(&f->read_wait, "Net: TestRuntime reset");
  fake_fail_wait(&f->accept_wait, "Net: TestRuntime reset");
  fake_fail_wait(&f->recv_wait, "Net: TestRuntime reset");
  fake_dgram_free(f->dgrams);
  sz_free(f->buf);
  memset(f, 0, sizeof *f);
  (void)i;
}

static void fake_sock_reset(void) {
  int i;
  ConnectPark *p = g_cpark;
  SzError *err = sz_error_new(6, "Net: TestRuntime reset");
  while (p) {
    ConnectPark *n = p->next;
    if (p->wait) {
      sz_deferred_fail_now(p->wait, err);
      sz_release(p->wait);
    }
    sz_free(p);
    p = n;
  }
  g_cpark = NULL;
  sz_release(err);
  for (i = 0; i < FAKE_CAP; i++)
    fake_slot_clear(&g_fsock[i]);
  g_next_fid = 1;
}

void sz_testrt_net_sock_gone(SzNetSock *s) {
  FakeSock *f;
  FakeSock *peer;
  if (!s || s->fake_id <= 0)
    return;
  f = fake_by_id(s->fake_id);
  if (!f)
    return;
  f->closed = 1;
  peer = fake_by_id(f->peer_id);
  fake_flush_read(f);
  fake_fail_wait(&f->accept_wait, "Net: socket closed");
  fake_fail_wait(&f->recv_wait, "Net: socket closed");
  if (peer) {
    peer->closed = 1;
    fake_flush_read(peer);
  }
}

static void fake_append(FakeSock *f, const char *data, size_t n) {
  size_t need;
  if (!f || !data || n == 0)
    return;
  need = f->len + n;
  if (need > f->cap) {
    size_t cap = f->cap ? f->cap : 64;
    char *nb;
    while (cap < need)
      cap *= 2;
    nb = (char *)sz_alloc(cap);
    if (f->len)
      memcpy(nb, f->buf, f->len);
    sz_free(f->buf);
    f->buf = nb;
    f->cap = cap;
  }
  memcpy(f->buf + f->len, data, n);
  f->len += n;
}

static SzString *fake_take(FakeSock *f, size_t n) {
  SzString *s;
  if (!f || f->len == 0 || n == 0)
    return sz_string_from_cstr("");
  if (n > f->len)
    n = f->len;
  s = sz_string_from_bytes(f->buf, n);
  if (n < f->len)
    memmove(f->buf, f->buf + n, f->len - n);
  f->len -= n;
  return s;
}

/* Close must still deliver buffered bytes to a parked or later read. */
static void fake_flush_read(FakeSock *f) {
  if (!f)
    return;
  if (f->read_wait && f->len > 0) {
    SzDeferred *w = f->read_wait;
    SzString *got = fake_take(f, f->read_want);
    f->read_wait = NULL;
    f->read_want = 0;
    sz_deferred_complete_now(w, got);
    sz_release(w);
    sz_release(got);
    return;
  }
  fake_fail_wait(&f->read_wait, "Net: socket closed");
}

static void fake_pair(FakeSock *a, FakeSock *b) {
  a->peer_id = b->id;
  b->peer_id = a->id;
  a->kind = FK_TCP;
  b->kind = FK_TCP;
}

static SzNetSock *fake_take_accept(FakeSock *ln) {
  int id;
  int i;
  FakeSock *srv;
  if (!ln || ln->accept_n <= 0)
    return NULL;
  id = ln->accept_q[0];
  for (i = 1; i < ln->accept_n; i++)
    ln->accept_q[i - 1] = ln->accept_q[i];
  ln->accept_n--;
  srv = fake_by_id(id);
  if (!srv)
    return NULL;
  return fake_wrap(srv);
}

static int fake_deliver_accept(FakeSock *ln, FakeSock *server) {
  if (!ln || !server)
    return 0;
  if (ln->accept_wait) {
    SzNetSock *wrap = fake_wrap(server);
    SzDeferred *w = ln->accept_wait;
    ln->accept_wait = NULL;
    sz_deferred_complete_now(w, wrap);
    sz_release(w);
    sz_release(wrap);
    return 1;
  }
  if (ln->accept_n >= 16)
    return 0;
  ln->accept_q[ln->accept_n++] = server->id;
  return 1;
}

static void fake_flush_connects(FakeSock *ln) {
  ConnectPark **pp = &g_cpark;
  while (*pp) {
    ConnectPark *p = *pp;
    if (p->port != ln->port) {
      pp = &p->next;
      continue;
    }
    *pp = p->next;
    {
      FakeSock *cli = fake_alloc(FK_TCP, ln->port);
      FakeSock *srv;
      SzNetSock *wrap;
      if (!cli) {
        sz_deferred_fail_now(p->wait, sz_error_new(6, "Net.tcpConnect: full"));
        sz_release(p->wait);
        sz_free(p);
        continue;
      }
      srv = fake_alloc(FK_TCP, ln->port);
      if (!srv) {
        fake_slot_clear(cli);
        sz_deferred_fail_now(p->wait, sz_error_new(6, "Net.tcpConnect: full"));
        sz_release(p->wait);
        sz_free(p);
        continue;
      }
      fake_pair(cli, srv);
      if (!fake_deliver_accept(ln, srv)) {
        fake_slot_clear(cli);
        fake_slot_clear(srv);
        sz_deferred_fail_now(p->wait, sz_error_new(6, "Net.tcpConnect: connect failed"));
        sz_release(p->wait);
        sz_free(p);
        continue;
      }
      wrap = fake_wrap(cli);
      sz_deferred_complete_now(p->wait, wrap);
      sz_release(p->wait);
      sz_release(wrap);
    }
    sz_free(p);
  }
}

static BoxResult *box_ok(void *ok) {
  BoxResult *r = (BoxResult *)rc_box_zero(sizeof(BoxResult));
  r->is_err = 0;
  r->as.ok = ok;
  return r;
}

static BoxResult *box_err(const char *msg) {
  BoxResult *r = (BoxResult *)rc_box_zero(sizeof(BoxResult));
  r->is_err = 1;
  r->as.err = sz_error_new(6, msg);
  return r;
}

static BoxResult *fake_connect_pair(int64_t port) {
  FakeSock *ln = fake_listen_port(port);
  FakeSock *cli;
  FakeSock *srv;
  if (!ln)
    return NULL;
  cli = fake_alloc(FK_TCP, port);
  if (!cli)
    return box_err("Net.tcpConnect: connect failed");
  srv = fake_alloc(FK_TCP, port);
  if (!srv) {
    fake_slot_clear(cli);
    return box_err("Net.tcpConnect: connect failed");
  }
  fake_pair(cli, srv);
  if (!fake_deliver_accept(ln, srv)) {
    fake_slot_clear(cli);
    fake_slot_clear(srv);
    return box_err("Net.tcpConnect: connect failed");
  }
  return box_ok(fake_wrap(cli));
}

static void *tcp_listen_now(void *env) {
  int64_t port = *(int64_t *)env;
  FakeSock *ln;
  if (port < 1 || port > 65535)
    return box_err("Net.tcpListen: port must be 1..65535");
  if (fake_listen_port(port))
    return box_err("Net.tcpListen: bind/listen failed");
  ln = fake_alloc(FK_LISTEN, port);
  if (!ln)
    return box_err("Net.tcpListen: bind/listen failed");
  fake_flush_connects(ln);
  return box_ok(fake_wrap(ln));
}

SzIo *sz_testrt_net_tcp_listen(int64_t port) {
  int64_t *box = (int64_t *)rc_box_zero(sizeof(int64_t));
  *box = port;
  sz_timeline_log_cstr("Net.tcpListen", "");
  {
    SzIo *io = fm_drop(sz_io_delay(tcp_listen_now, box), unwrap_box, NULL);
    sz_release(box);
    return io;
  }
}

typedef struct TcpConnPack {
  SzString *host;
  int64_t port;
} TcpConnPack;

static void *tcp_connect_now(void *env) {
  TcpConnPack *p = (TcpConnPack *)env;
  BoxResult *got;
  const char *host = p && p->host ? sz_string_cstr(p->host) : "";
  if (!p || p->port < 1 || p->port > 65535)
    return box_err("Net.tcpConnect: invalid port");
  if (!host_eq_ci(host, "127.0.0.1") && !host_eq_ci(host, "localhost") &&
      !host_eq_ci(host, "::1"))
    return box_err("Net.tcpConnect: host must be an IP literal");
  got = fake_connect_pair(p->port);
  if (got)
    return got;
  return NULL;
}

static SzIo *after_tcp_connect(void *value, void *env) {
  TcpConnPack *p = (TcpConnPack *)env;
  BoxResult *got;
  ConnectPark *c;
  int64_t port = p ? p->port : 0;
  if (p) {
    sz_release(p->host);
    p->host = NULL;
  }
  if (value)
    return unwrap_box(value, NULL);
  got = fake_connect_pair(port);
  if (got)
    return unwrap_box(got, NULL);
  c = (ConnectPark *)sz_alloc(sizeof(ConnectPark));
  c->port = port;
  c->wait = sz_deferred_make();
  c->next = g_cpark;
  g_cpark = c;
  return sz_deferred_get(c->wait);
}

SzIo *sz_testrt_net_tcp_connect(SzString *host, int64_t port) {
  TcpConnPack *p;
  if (!host)
    sz_panic("sz_testrt_net_tcp_connect(null)");
  sz_timeline_log_cstr("Net.tcpConnect", sz_string_cstr(host));
  p = (TcpConnPack *)sz_rc_alloc(sizeof(TcpConnPack), SZ_RC_BOX);
  memset(p, 0, sizeof(TcpConnPack));
  sz_retain(host);
  p->host = host;
  p->port = port;
  {
    SzIo *io = fm_drop(sz_io_delay(tcp_connect_now, p), after_tcp_connect, p);
    sz_release(p);
    return io;
  }
}

static void *tcp_accept_now(void *env) {
  SzNetSock *ln = (SzNetSock *)env;
  FakeSock *f = ln ? fake_by_id(ln->fake_id) : NULL;
  SzNetSock *wrap;
  if (!f || f->kind != FK_LISTEN || f->closed)
    return box_err("Net.tcpAccept: not a listener");
  wrap = fake_take_accept(f);
  if (wrap)
    return box_ok(wrap);
  return NULL;
}

static SzIo *after_tcp_accept(void *value, void *env) {
  SzNetSock *ln = (SzNetSock *)env;
  FakeSock *f;
  SzNetSock *wrap;
  SzDeferred *d;
  if (value)
    return unwrap_box(value, NULL);
  f = ln ? fake_by_id(ln->fake_id) : NULL;
  if (!f || f->kind != FK_LISTEN || f->closed)
    return sz_io_fail_cstr("Net.tcpAccept: not a listener");
  wrap = fake_take_accept(f);
  if (wrap)
    return pure_drop(wrap);
  d = sz_deferred_make();
  f->accept_wait = d;
  wrap = fake_take_accept(f);
  if (wrap) {
    f->accept_wait = NULL;
    sz_release(d);
    return pure_drop(wrap);
  }
  return sz_deferred_get(d);
}

SzIo *sz_testrt_net_tcp_accept(SzNetSock *listener) {
  if (!listener)
    sz_panic("sz_testrt_net_tcp_accept(null)");
  sz_timeline_log_cstr("Net.tcpAccept", "");
  return fm_drop(sz_io_delay(tcp_accept_now, listener), after_tcp_accept,
                 listener);
}

typedef struct TcpRW {
  SzNetSock *sock;
  SzString *data;
  int64_t n;
} TcpRW;

static void *tcp_read_now(void *env) {
  TcpRW *op = (TcpRW *)env;
  FakeSock *f = op && op->sock ? fake_by_id(op->sock->fake_id) : NULL;
  size_t want;
  if (!f)
    return box_err("Net.tcpRead: closed");
  want = op->n > 0 ? (size_t)op->n : 0;
  if (want > FAKE_READ_MAX)
    want = FAKE_READ_MAX;
  if (want == 0)
    return box_ok(sz_string_from_cstr(""));
  if (f->len > 0)
    return box_ok(fake_take(f, want));
  if (f->closed)
    return box_err("Net.tcpRead: closed");
  return NULL;
}

static SzIo *after_tcp_read(void *value, void *env) {
  TcpRW *op = (TcpRW *)env;
  FakeSock *f;
  SzDeferred *d;
  size_t want;
  if (value)
    return unwrap_box(value, NULL);
  f = op && op->sock ? fake_by_id(op->sock->fake_id) : NULL;
  if (!f)
    return sz_io_fail_cstr("Net.tcpRead: closed");
  want = op->n > 0 ? (size_t)op->n : 0;
  if (want > FAKE_READ_MAX)
    want = FAKE_READ_MAX;
  if (f->len > 0)
    return unwrap_box(box_ok(fake_take(f, want)), NULL);
  if (f->closed)
    return sz_io_fail_cstr("Net.tcpRead: closed");
  d = sz_deferred_make();
  f->read_wait = d;
  f->read_want = want;
  if (f->len > 0) {
    SzString *got = fake_take(f, want);
    f->read_wait = NULL;
    f->read_want = 0;
    sz_release(d);
    return pure_drop(got);
  }
  return sz_deferred_get(d);
}

SzIo *sz_testrt_net_tcp_read(SzNetSock *conn, int64_t n) {
  TcpRW *op;
  if (!conn)
    sz_panic("sz_testrt_net_tcp_read(null)");
  sz_timeline_log_cstr("Net.tcpRead", "");
  op = (TcpRW *)sz_rc_alloc(sizeof(TcpRW), SZ_RC_BOX);
  memset(op, 0, sizeof(TcpRW));
  sz_retain(conn);
  op->sock = conn;
  op->n = n;
  {
    SzIo *io = fm_drop(sz_io_delay(tcp_read_now, op), after_tcp_read, op);
    sz_release(op);
    return io;
  }
}

static void *tcp_write_now(void *env) {
  TcpRW *op = (TcpRW *)env;
  FakeSock *f = op && op->sock ? fake_by_id(op->sock->fake_id) : NULL;
  FakeSock *peer;
  const char *data;
  size_t n;
  if (!f || f->closed)
    return box_err("Net.tcpWrite: closed");
  peer = fake_by_id(f->peer_id);
  if (!peer || peer->closed)
    return box_err("Net.tcpWrite: closed");
  data = op->data ? sz_string_cstr(op->data) : "";
  n = op->data ? (size_t)sz_string_len(op->data) : 0;
  fake_append(peer, data, n);
  if (peer->read_wait) {
    SzDeferred *w = peer->read_wait;
    SzString *got;
    size_t want = peer->read_want;
    peer->read_wait = NULL;
    peer->read_want = 0;
    got = fake_take(peer, want);
    sz_deferred_complete_now(w, got);
    sz_release(w);
    sz_release(got);
  }
  sz_release(op->sock);
  op->sock = NULL;
  sz_release(op->data);
  op->data = NULL;
  return box_ok(NULL);
}

SzIo *sz_testrt_net_tcp_write(SzNetSock *conn, SzString *s) {
  TcpRW *op;
  if (!conn || !s)
    sz_panic("sz_testrt_net_tcp_write(null)");
  sz_timeline_log_cstr("Net.tcpWrite", sz_string_cstr(s));
  op = (TcpRW *)sz_rc_alloc(sizeof(TcpRW), SZ_RC_BOX);
  memset(op, 0, sizeof(TcpRW));
  sz_retain(conn);
  sz_retain(s);
  op->sock = conn;
  op->data = s;
  {
    SzIo *io = fm_drop(sz_io_delay(tcp_write_now, op), unwrap_box, NULL);
    sz_release(op);
    return io;
  }
}

static void *tcp_close_now(void *env) {
  SzNetSock *s = (SzNetSock *)env;
  sz_testrt_net_sock_gone(s);
  return box_ok(NULL);
}

SzIo *sz_testrt_net_tcp_close(SzNetSock *sock) {
  if (!sock)
    sz_panic("sz_testrt_net_tcp_close(null)");
  sz_timeline_log_cstr("Net.tcpClose", "");
  return fm_drop(sz_io_delay(tcp_close_now, sock), unwrap_box, NULL);
}

static void *udp_bind_now(void *env) {
  int64_t port = *(int64_t *)env;
  FakeSock *f;
  if (port < 0 || port > 65535)
    return box_err("Net.udpBind: port must be 0..65535");
  if (port != 0 && fake_udp_port(port))
    return box_err("Net.udpBind: bind failed");
  f = fake_alloc(FK_UDP, port);
  if (!f)
    return box_err("Net.udpBind: bind failed");
  if (f->port == 0)
    f->port = 40000 + f->id;
  return box_ok(fake_wrap(f));
}

SzIo *sz_testrt_net_udp_bind(int64_t port) {
  int64_t *box = (int64_t *)rc_box_zero(sizeof(int64_t));
  *box = port;
  sz_timeline_log_cstr("Net.udpBind", "");
  {
    SzIo *io = fm_drop(sz_io_delay(udp_bind_now, box), unwrap_box, NULL);
    sz_release(box);
    return io;
  }
}

typedef struct UdpSendPack {
  SzNetSock *sock;
  SzString *host;
  SzString *data;
  int64_t port;
} UdpSendPack;

static void fake_dgram_push(FakeSock *dst, FakeDgram *d) {
  d->next = NULL;
  if (dst->dgrams_tail)
    dst->dgrams_tail->next = d;
  else
    dst->dgrams = d;
  dst->dgrams_tail = d;
}

static FakeDgram *fake_dgram_pop(FakeSock *f) {
  FakeDgram *d = f->dgrams;
  if (!d)
    return NULL;
  f->dgrams = d->next;
  if (!f->dgrams)
    f->dgrams_tail = NULL;
  d->next = NULL;
  return d;
}

static void *udp_send_now(void *env) {
  UdpSendPack *p = (UdpSendPack *)env;
  FakeSock *src = p && p->sock ? fake_by_id(p->sock->fake_id) : NULL;
  FakeSock *dst;
  FakeDgram *d;
  const char *data;
  const char *h;
  size_t n;
  char canon[64];
  int fam;
  if (!src || src->kind != FK_UDP || src->closed)
    return box_err("Net.udpSend: closed");
  if (p->port < 1 || p->port > 65535)
    return box_err("Net.udpSend: host must be an IP literal");
  h = p->host ? sz_string_cstr(p->host) : "";
  fam = sz_net_host_family(h, canon, sizeof canon);
  if (!fam)
    return box_err("Net.udpSend: host must be an IP literal");
  if (fam == 6)
    return box_err("Net.udpSend: send failed");
  dst = fake_udp_port(p->port);
  if (!dst)
    return box_err("Net.udpSend: send failed");
  data = p->data ? sz_string_cstr(p->data) : "";
  n = p->data ? (size_t)sz_string_len(p->data) : 0;
  d = (FakeDgram *)sz_alloc(sizeof(FakeDgram));
  memset(d, 0, sizeof(FakeDgram));
  d->host = sz_strdup(canon[0] ? canon : "127.0.0.1");
  d->port = src->port;
  d->data = (char *)sz_alloc(n + 1);
  if (n)
    memcpy(d->data, data, n);
  d->data[n] = 0;
  d->len = n;
  if (dst->recv_wait) {
    SzDeferred *w = dst->recv_wait;
    SzString *hs = sz_string_from_cstr(d->host);
    void *pn = sz_box_i64(d->port);
    SzString *ds = sz_string_from_bytes(d->data, d->len);
    SzPair *inner = sz_pair_new(pn, ds);
    SzPair *outer = sz_pair_new(hs, inner);
    dst->recv_wait = NULL;
    sz_release(hs);
    sz_release(pn);
    sz_release(ds);
    sz_release(inner);
    sz_deferred_complete_now(w, outer);
    sz_release(w);
    sz_release(outer);
    fake_dgram_free(d);
  } else {
    fake_dgram_push(dst, d);
  }
  return box_ok(NULL);
}

SzIo *sz_testrt_net_udp_send(SzNetSock *sock, SzString *host, int64_t port,
                            SzString *data) {
  UdpSendPack *p;
  if (!sock || !host || !data)
    sz_panic("sz_testrt_net_udp_send(null)");
  sz_timeline_log_cstr("Net.udpSend", sz_string_cstr(host));
  p = (UdpSendPack *)sz_rc_alloc(sizeof(UdpSendPack), SZ_RC_BOX);
  memset(p, 0, sizeof(UdpSendPack));
  sz_retain(sock);
  sz_retain(host);
  sz_retain(data);
  p->sock = sock;
  p->host = host;
  p->port = port;
  p->data = data;
  {
    SzIo *io = fm_drop(sz_io_delay(udp_send_now, p), unwrap_box, NULL);
    sz_release(p);
    return io;
  }
}

typedef struct UdpRecvPack {
  SzNetSock *sock;
  int64_t n;
} UdpRecvPack;

static void *udp_recv_now(void *env) {
  UdpRecvPack *p = (UdpRecvPack *)env;
  FakeSock *f = p && p->sock ? fake_by_id(p->sock->fake_id) : NULL;
  FakeDgram *d;
  SzString *hs;
  void *pn;
  SzString *ds;
  SzPair *inner;
  SzPair *outer;
  size_t n;
  if (!f || f->kind != FK_UDP || f->closed)
    return box_err("Net.udpRecv: closed");
  if (!f->dgrams)
    return NULL;
  d = fake_dgram_pop(f);
  n = d->len;
  if (p->n > 0 && (size_t)p->n < n)
    n = (size_t)p->n;
  hs = sz_string_from_cstr(d->host);
  pn = sz_box_i64(d->port);
  ds = sz_string_from_bytes(d->data, n);
  inner = sz_pair_new(pn, ds);
  outer = sz_pair_new(hs, inner);
  sz_release(hs);
  sz_release(pn);
  sz_release(ds);
  sz_release(inner);
  d->next = NULL;
  fake_dgram_free(d);
  return box_ok(outer);
}

static SzIo *after_udp_recv(void *value, void *env) {
  UdpRecvPack *p = (UdpRecvPack *)env;
  FakeSock *f;
  SzDeferred *d;
  if (value)
    return unwrap_box(value, NULL);
  f = p && p->sock ? fake_by_id(p->sock->fake_id) : NULL;
  if (!f || f->kind != FK_UDP || f->closed)
    return sz_io_fail_cstr("Net.udpRecv: closed");
  if (f->dgrams) {
    void *box = udp_recv_now(p);
    return unwrap_box(box, NULL);
  }
  d = sz_deferred_make();
  f->recv_wait = d;
  if (f->dgrams) {
    void *box;
    f->recv_wait = NULL;
    sz_release(d);
    box = udp_recv_now(p);
    return unwrap_box(box, NULL);
  }
  return sz_deferred_get(d);
}

SzIo *sz_testrt_net_udp_recv(SzNetSock *sock, int64_t n) {
  UdpRecvPack *p;
  if (!sock)
    sz_panic("sz_testrt_net_udp_recv(null)");
  sz_timeline_log_cstr("Net.udpRecv", "");
  p = (UdpRecvPack *)sz_rc_alloc(sizeof(UdpRecvPack), SZ_RC_BOX);
  memset(p, 0, sizeof(UdpRecvPack));
  sz_retain(sock);
  p->sock = sock;
  p->n = n;
  {
    SzIo *io = fm_drop(sz_io_delay(udp_recv_now, p), after_udp_recv, p);
    sz_release(p);
    return io;
  }
}

SzIo *sz_testrt_net_udp_close(SzNetSock *sock) {
  if (!sock)
    sz_panic("sz_testrt_net_udp_close(null)");
  sz_timeline_log_cstr("Net.udpClose", "");
  return fm_drop(sz_io_delay(tcp_close_now, sock), unwrap_box, NULL);
}

/* --- sys / console ------------------------------------------------------- */

static int g_sys_fake = 0;
static int g_args_override = 0;
static char **g_fake_argv = NULL;
static int g_fake_argc = 0;

static char *g_stdin_buf = NULL;
static size_t g_stdin_len = 0;
static size_t g_stdin_off = 0;

static char *g_stdout_buf = NULL;
static size_t g_stdout_len = 0;
static size_t g_stdout_cap = 0;

#define ENV_CAP 32
static char *g_env_keys[ENV_CAP];
static char *g_env_vals[ENV_CAP];
static int g_env_n;

#define PROC_CAP 32
static int64_t g_proc[PROC_CAP];
static int g_proc_n;

static void env_free_all(void) {
  int i;
  for (i = 0; i < g_env_n; i++) {
    sz_free(g_env_keys[i]);
    sz_free(g_env_vals[i]);
    g_env_keys[i] = NULL;
    g_env_vals[i] = NULL;
  }
  g_env_n = 0;
}

void sz_testrt_env_set(const char *key, const char *val) {
  int i;
  if (!key || !key[0])
    return;
  if (!val)
    val = "";
  for (i = 0; i < g_env_n; i++) {
    if (strcmp(g_env_keys[i], key) == 0) {
      sz_free(g_env_vals[i]);
      g_env_vals[i] = sz_strdup(val);
      return;
    }
  }
  if (g_env_n >= ENV_CAP)
    return;
  g_env_keys[g_env_n] = sz_strdup(key);
  g_env_vals[g_env_n] = sz_strdup(val);
  g_env_n++;
}

const char *sz_testrt_env_get(const char *key) {
  int i;
  if (!key)
    return NULL;
  for (i = 0; i < g_env_n; i++) {
    if (strcmp(g_env_keys[i], key) == 0)
      return g_env_vals[i];
  }
  return NULL;
}

static void proc_clear(void) { g_proc_n = 0; }

void sz_testrt_proc_put(int64_t pid) {
  int i;
  if (pid <= 0)
    return;
  for (i = 0; i < g_proc_n; i++) {
    if (g_proc[i] == pid)
      return;
  }
  if (g_proc_n >= PROC_CAP)
    return;
  g_proc[g_proc_n++] = pid;
}

int sz_testrt_proc_alive(int64_t pid) {
  int i;
  if (pid <= 0)
    return 0;
  for (i = 0; i < g_proc_n; i++) {
    if (g_proc[i] == pid)
      return 1;
  }
  return 0;
}

void sz_testrt_proc_kill(int64_t pid) {
  int i;
  for (i = 0; i < g_proc_n; i++) {
    if (g_proc[i] == pid) {
      g_proc[i] = g_proc[g_proc_n - 1];
      g_proc_n--;
      return;
    }
  }
}

static void free_fake_argv(void) {
  int i;
  if (!g_fake_argv)
    return;
  for (i = 0; i < g_fake_argc; i++)
    sz_free(g_fake_argv[i]);
  sz_free(g_fake_argv);
  g_fake_argv = NULL;
  g_fake_argc = 0;
  g_args_override = 0;
}

static void sz_testrt_sys_reset_live(void) {
  free_fake_argv();
  sz_free(g_stdin_buf);
  g_stdin_buf = NULL;
  g_stdin_len = 0;
  g_stdin_off = 0;
  sz_free(g_stdout_buf);
  g_stdout_buf = NULL;
  g_stdout_len = 0;
  g_stdout_cap = 0;
  env_free_all();
  proc_clear();
  g_sys_fake = 0;
}

void sz_testrt_stdout_reset(void) {
  if (g_stdout_buf)
    g_stdout_buf[0] = '\0';
  g_stdout_len = 0;
}

void sz_testrt_stdout_write(const char *bytes, size_t n) {
  size_t need;
  if (!bytes)
    bytes = "";
  need = g_stdout_len + n + 1; /* bytes + NUL */
  if (need > g_stdout_cap) {
    size_t cap = g_stdout_cap ? g_stdout_cap : 64;
    char *nb;
    while (cap < need)
      cap *= 2;
    nb = (char *)sz_alloc(cap);
    if (g_stdout_buf && g_stdout_len)
      memcpy(nb, g_stdout_buf, g_stdout_len);
    sz_free(g_stdout_buf);
    g_stdout_buf = nb;
    g_stdout_cap = cap;
  }
  if (n)
    memcpy(g_stdout_buf + g_stdout_len, bytes, n);
  g_stdout_len += n;
  g_stdout_buf[g_stdout_len] = '\0';
}

void sz_testrt_stdout_append(const char *line) {
  if (!line)
    line = "";
  sz_testrt_stdout_write(line, strlen(line));
  sz_testrt_stdout_write("\n", 1);
}

const char *sz_testrt_stdout_cstr(void) {
  return g_stdout_buf ? g_stdout_buf : "";
}

void sz_testrt_stdin_feed(const char *text) {
  size_t n;
  if (!text)
    text = "";
  n = strlen(text);
  sz_free(g_stdin_buf);
  g_stdin_buf = (char *)sz_alloc(n + 1);
  memcpy(g_stdin_buf, text, n + 1);
  g_stdin_len = n;
  g_stdin_off = 0;
}

void sz_testrt_sys_set_args(int argc, char **argv) {
  int i;
  free_fake_argv();
  if (argc < 0)
    argc = 0;
  g_fake_argc = argc;
  g_fake_argv = (char **)sz_alloc(sizeof(char *) * (size_t)(argc + 1));
  for (i = 0; i < argc; i++) {
    const char *s = argv && argv[i] ? argv[i] : "";
    size_t n = strlen(s);
    g_fake_argv[i] = (char *)sz_alloc(n + 1);
    memcpy(g_fake_argv[i], s, n + 1);
  }
  g_fake_argv[argc] = NULL;
  g_args_override = 1;
}

int sz_testrt_sys_has_args_override(void) { return g_args_override; }

SzList *sz_testrt_sys_args_list(void) {
  SzList *acc = sz_list_nil();
  int i;
  /* Override stores user args only (no argv[0]). */
  for (i = g_fake_argc - 1; i >= 0; i--) {
    SzString *s = sz_string_from_cstr(g_fake_argv[i] ? g_fake_argv[i] : "");
    SzList *old = acc;
    acc = sz_list_cons(s, old);
    sz_release(s);
    sz_release(old);
  }
  return acc;
}

static void *testrt_read_line_thunk(void *env) {
  size_t start;
  size_t end;
  (void)env;
  if (!g_stdin_buf || g_stdin_off >= g_stdin_len)
    return sz_string_from_cstr("");
  start = g_stdin_off;
  end = start;
  while (end < g_stdin_len && g_stdin_buf[end] != '\n')
    end++;
  g_stdin_off = end < g_stdin_len ? end + 1 : end;
  /* Strip trailing CR for CRLF. */
  if (end > start && g_stdin_buf[end - 1] == '\r')
    end--;
  return sz_string_from_bytes(g_stdin_buf + start, end - start);
}

SzIo *sz_testrt_sys_read_line(void) {
  return sz_io_delay(testrt_read_line_thunk, NULL);
}

static void *testrt_read_n_thunk(void *env) {
  int64_t n = sz_unbox_i64(env);
  size_t want;
  size_t avail;
  size_t take;
  void *s;
  if (n <= 0)
    return sz_string_from_cstr("");
  if (!g_stdin_buf || g_stdin_off >= g_stdin_len)
    return sz_string_from_cstr("");
  want = (size_t)n;
  avail = g_stdin_len - g_stdin_off;
  take = want < avail ? want : avail;
  s = sz_string_from_bytes(g_stdin_buf + g_stdin_off, take);
  g_stdin_off += take;
  return s;
}

SzIo *sz_testrt_sys_read(int64_t n) {
  void *b = sz_box_i64(n);
  SzIo *io = sz_io_delay(testrt_read_n_thunk, b);
  sz_release(b);
  return io;
}

/* Copy these process keys into the sealed map. Sys.getenv can read them.
 * SCUZZ_TESTRT tells a program that simulation is on. */
static void env_seed_drive(void) {
  static const char *const keys[] = {"SCUZZ_SERVE", "SCUZZ_KIT", "SCUZZ_TESTRT"};
  size_t i;
  const char *v;
  for (i = 0; i < sizeof keys / sizeof keys[0]; i++) {
    v = getenv(keys[i]);
    if (v && v[0])
      sz_testrt_env_set(keys[i], v);
  }
}

static void sz_testrt_sys_install(void) {
  sz_testrt_sys_reset_live();
  g_sys_fake = 1;
  env_seed_drive();
}

int sz_testrt_sys_is_fake(void) { return g_sys_fake; }

/* --- install / reset ----------------------------------------------------- */

static void delay_ms(long ms) {
  struct timespec ts;
  if (ms <= 0)
    return;
  ts.tv_sec = (time_t)(ms / 1000);
  ts.tv_nsec = (long)(ms % 1000) * 1000000L;
  while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
    ;
}

static void run_delay(void) {
  const char *raw = getenv("SCUZZ_RUN_DELAY_MS");
  const char *probe = getenv("SCUZZ_REJECTION_DUMP");
  char *end;
  long ms;
  if (!raw || !raw[0] || !probe || !probe[0])
    return;
  ms = strtol(raw, &end, 10);
  if (*end || ms < 0 || ms > 30000)
    sz_panic("invalid run delay");
  unsetenv("SCUZZ_RUN_DELAY_MS");
  delay_ms(ms);
}

void sz_testrt_install(void) {
  uint64_t rand_seed = 42;
  const char *rs;
  run_delay();
  fault_arm_from_env();
  sz_testrt_clock_install(1);
  rs = getenv("SCUZZ_RAND_SEED");
  if (rs && rs[0]) {
    char *end = NULL;
    unsigned long long parsed;
    errno = 0;
    parsed = strtoull(rs, &end, 10);
    /* Unset or 0 keeps 42. Reject a malformed seed loudly: a mistyped repro
     * seed must not silently run a different stream. */
    if (errno == 0 && end != rs && *end == '\0') {
      if (parsed != 0)
        rand_seed = (uint64_t)parsed;
    } else {
      fprintf(stderr, "scuzz: ignoring malformed SCUZZ_RAND_SEED='%s'\n", rs);
    }
  }
  sz_testrt_random_install(rand_seed);
  sz_testrt_fs_install();
  {
    const char *live = getenv("SCUZZ_NET_LIVE");
    if (live && live[0] == '1')
      sz_testrt_net_reset_live();
    else
      sz_testrt_net_install();
  }
  sz_testrt_sys_install();
}

void sz_testrt_reset(void) {
  g_fault_kind = 0;
  g_fault_mode = SZ_FAULT_FAIL;
  g_fault_n = 0;
  g_fault_seed = 0;
  g_fault_storm = 0;
  g_fault_partial = 0;
  g_fault_after = 0;
  g_fault_count_fs = 0;
  g_fault_count_net = 0;
  g_fault_count_queue = 0;
  g_fault_fail_msg = NULL;
  g_fault_hold = 0;
  g_idle_have = 0;
  g_idle_bytes = 0;
  g_idle_count = 0;
  g_heap_have = 0;
  g_sess_have = 0;
  g_skip_orphan_cancel = 0;
  g_skip_unstepped_ensure = 0;
  sz_property_session_reset();
  sz_testrt_clock_reset_live();
  sz_testrt_random_reset_live();
  sz_testrt_fs_reset_live();
  sz_testrt_net_reset_live();
  sz_testrt_sys_reset_live();
}

/* --- residual properties (armed under SCUZZ_TESTRT=1) -------------------------- */

static char *g_property_a11y = NULL;
static char *g_property_last_hit = NULL;
static char *g_hit_event = NULL;
static int g_replay;
static const char *g_replay_a11y;
static const char *g_replay_last_hit;
static const char *g_replay_signals;

void sz_property_stash_a11y(const char *dump) {
  size_t n;
  char *copy;
  if (g_property_a11y) {
    free(g_property_a11y);
    g_property_a11y = NULL;
  }
  if (!dump)
    dump = "";
  n = strlen(dump);
  copy = (char *)malloc(n + 1);
  if (!copy)
    sz_panic("timeline: out of memory");
  memcpy(copy, dump, n + 1);
  g_property_a11y = copy;
}

int64_t sz_property_a11y_has(SzString *needle) {
  const char *n = needle ? sz_string_cstr(needle) : "";
  const char *hay = g_replay ? g_replay_a11y : g_property_a11y;
  if (!hay || !n[0])
    return 0;
  return strstr(hay, n) != NULL ? 1 : 0;
}

void sz_property_note_hit(const char *desc) {
  size_t n;
  char *copy;
  free(g_hit_event);
  g_hit_event = NULL;
  if (!desc || !desc[0])
    return;
  n = strlen(desc);
  copy = (char *)malloc(n + 1);
  if (!copy)
    sz_panic("timeline: out of memory");
  memcpy(copy, desc, n + 1);
  g_hit_event = copy;
}

void sz_property_stash_last_hit(const char *desc) {
  size_t n;
  char *copy;
  if (g_property_last_hit) {
    free(g_property_last_hit);
    g_property_last_hit = NULL;
  }
  if (!desc)
    desc = "";
  n = strlen(desc);
  copy = (char *)malloc(n + 1);
  if (!copy)
    sz_panic("timeline: out of memory");
  memcpy(copy, desc, n + 1);
  g_property_last_hit = copy;
}

int64_t sz_property_last_hit_has(SzString *needle) {
  const char *n = needle ? sz_string_cstr(needle) : "";
  const char *hay = g_replay ? g_replay_last_hit : g_property_last_hit;
  if (!hay || !n[0])
    return 0;
  return strstr(hay, n) != NULL ? 1 : 0;
}

static void print_drive_args(void) {
  const char *path = getenv("SCUZZ_DRIVE_SCRIPT");
  FILE *f;
  char line[256];
  if (!path || !path[0])
    path = getenv("SCUZZ_UI_SCRIPT");
  if (!path || !path[0])
    return;
  f = fopen(path, "r");
  if (!f)
    return;
  if (fgets(line, sizeof line, f)) {
    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
      line[--n] = 0;
    if (n > 0)
      fprintf(stderr, "scuzz:   args: %s\n", line);
  }
  fclose(f);
}

static void rejection_delay(void) {
  const char *raw = getenv("SCUZZ_REJECTION_DELAY_MS");
  char *end;
  long ms;
  if (!raw || !raw[0])
    return;
  ms = strtol(raw, &end, 10);
  if (*end || ms < 0 || ms > 30000)
    sz_panic("invalid rejection delay");
  delay_ms(ms);
}

static void rejection_record(const char *reason) {
  const char *path = getenv("SCUZZ_REJECTION_DUMP");
  char temporary[4096];
  FILE *file;
  int failed;
  if (!path || !path[0])
    return;
  rejection_delay();
  if (snprintf(temporary, sizeof temporary, "%s.tmp", path) >=
      (int)sizeof temporary)
    sz_panic("rejection path is too long");
  file = fopen(temporary, "w");
  if (!file)
    sz_panic("cannot write rejection evidence");
  failed = fprintf(file, "v1\n%s\n", reason) < 0;
  if (fclose(file) != 0)
    failed = 1;
  if (failed || rename(temporary, path) != 0) {
    remove(temporary);
    sz_panic("cannot publish rejection evidence");
  }
}

void sz_property_reject_error(const SzError *error) {
  if (error && error->code == SZ_ERROR_PROPERTY_REJECT)
    rejection_record(sz_string_cstr(error->message));
}

static void property_rule_record(SzString *name) {
  SzString *label = name ? name : sz_string_from_cstr("?");
  SzString *hex = sz_hex_encode(label);
  SzString *prefix = sz_string_from_cstr("R:");
  SzString *key = sz_string_concat(prefix, hex);
  sz_coverage_hit_key(sz_string_cstr(key));
  sz_release(key);
  sz_release(prefix);
  sz_release(hex);
  if (!name)
    sz_release(label);
}

static SzIo *property_assert_run(void *value, void *env) {
  SzPair *pack = (SzPair *)env;
  SzString *name = (SzString *)pack->left;
  int64_t ok = sz_unbox_i64(pack->right);
  char buf[512];
  (void)value;
  property_rule_record(name);
  if (ok)
    return pure_drop(NULL);
  snprintf(buf, sizeof buf, "oracle %s rejected", name ? sz_string_cstr(name) : "?");
  fprintf(stderr, "scuzz: %s\n", buf);
  print_drive_args();
  {
    SzError *error = sz_error_new(SZ_ERROR_PROPERTY_REJECT, buf);
    error->message->rejection = 1;
    SzIo *io = sz_io_fail(error);
    sz_release(error);
    return io;
  }
}

SzIo *sz_property_assert(SzString *name, int64_t ok) {
  const char *tr = getenv("SCUZZ_TESTRT");
  void *boxed;
  SzPair *pack;
  SzIo *io;
  if (!tr || tr[0] != '1')
    return pure_drop(NULL);
  boxed = sz_box_i64(ok);
  pack = sz_pair_new(name, boxed);
  sz_release(boxed);
  io = fm_drop(sz_io_pure(NULL), property_assert_run, pack);
  sz_release(pack);
  return io;
}

/* An assumption ends this input. It cannot recover as an IO error. */
void sz_property_assume(SzString *name, int64_t ok) {
  const char *tr = getenv("SCUZZ_TESTRT");
  const char *path;
  const char *reason;
  FILE *f;
  if (!tr || tr[0] != '1' || ok)
    return;
  reason = name ? sz_string_cstr(name) : "unnamed assumption";
  if (!reason[0])
    reason = "unnamed assumption";
  path = getenv("SCUZZ_EXCLUSION_DUMP");
  if (path && path[0]) {
    f = fopen(path, "w");
    if (!f)
      sz_panic("cannot write exclusion reason");
    if (fwrite(reason, 1, strlen(reason), f) != strlen(reason))
      sz_panic("cannot write exclusion reason");
    if (fclose(f) != 0)
      sz_panic("cannot write exclusion reason");
  }
  fprintf(stderr, "scuzz: excluded input: %s\n", reason);
  fflush(stderr);
  _exit(77);
}

void sz_property_check(SzString *name, int64_t ok) {
  const char *tr = getenv("SCUZZ_TESTRT");
  char buf[256];
  if (!tr || tr[0] != '1')
    return;
  property_rule_record(name);
  if (ok)
    return;
  snprintf(buf, sizeof buf, "property check failed: %s",
           name ? sz_string_cstr(name) : "?");
  fprintf(stderr, "scuzz: %s\n", buf);
  rejection_record(buf);
  sz_panic(buf);
}

#define SZ_SOMETIMES_MAX 64
static char *g_sometimes[SZ_SOMETIMES_MAX];
static int g_sometimes_n;

static void sometimes_record(const char *s) {
  int i;
  size_t n;
  char *copy;
  for (i = 0; i < g_sometimes_n; i++) {
    if (strcmp(g_sometimes[i], s) == 0)
      return;
  }
  if (g_sometimes_n >= SZ_SOMETIMES_MAX)
    return;
  n = strlen(s);
  copy = (char *)malloc(n + 1);
  if (!copy)
    sz_panic("timeline: out of memory");
  memcpy(copy, s, n + 1);
  g_sometimes[g_sometimes_n++] = copy;
  /* Reachability names stay live. Do not treat that retain as a UI leak. */
  sz_testrt_ui_idle_reset();
}

void sz_property_sometimes(SzString *name) {
  const char *tr = getenv("SCUZZ_TESTRT");
  const char *s;
  if (!tr || tr[0] != '1')
    return;
  s = name ? sz_string_cstr(name) : "";
  if (!s[0])
    return;
  sometimes_record(s);
}

/* Claim antecedent firing. A Timeline.driveHas guard whose needle matches
 * no drive line in the campaign stays true on every state. The dump holds
 * the distinct drive lines; the campaign applies the same substring rule. */
#define SZ_CLAIM_DRIVE_MAX 512
static char *g_claim_drive[SZ_CLAIM_DRIVE_MAX];
static int g_claim_drive_n;

static void claim_drive_note(const char *name) {
  int i;
  size_t n;
  char *copy;
  if (!name || !name[0])
    return;
  for (i = 0; i < g_claim_drive_n; i++)
    if (strcmp(g_claim_drive[i], name) == 0)
      return;
  if (g_claim_drive_n >= SZ_CLAIM_DRIVE_MAX)
    return;
  n = strlen(name);
  copy = (char *)malloc(n + 1);
  if (!copy)
    sz_panic("timeline: out of memory");
  memcpy(copy, name, n + 1);
  g_claim_drive[g_claim_drive_n++] = copy;
  /* Reachability names stay live. Do not treat that retain as a UI leak. */
  sz_testrt_ui_idle_reset();
}

void sz_timeline_claim_flush(void) {
  const char *path = getenv("SCUZZ_CLAIM_DUMP");
  FILE *f;
  int i;
  if (!path || !path[0])
    return;
  f = fopen(path, "a");
  if (!f)
    return;
  for (i = 0; i < g_claim_drive_n; i++)
    fprintf(f, "drive\t%s\n", g_claim_drive[i]);
  fclose(f);
}

void sz_property_sometimes_flush(void) {
  const char *path = getenv("SCUZZ_SOMETIMES_DUMP");
  FILE *f;
  int i;
  if (!path || !path[0])
    return;
  f = fopen(path, "a");
  if (!f)
    return;
  for (i = 0; i < g_sometimes_n; i++)
    fprintf(f, "%s\n", g_sometimes[i]);
  fclose(f);
}

/* Campaign reachability for afterHit / onHit. A missing hit still leaves
 * the per-timeline verdict valid. The campaign unions triggered names. */
static void trigger_note(SzString *hit, int fired) {
  const char *path = getenv("SCUZZ_TRIGGER_DUMP");
  const char *s;
  FILE *f;
  if (!path || !path[0])
    return;
  s = hit ? sz_string_cstr(hit) : "";
  if (!s[0])
    return;
  f = fopen(path, "a");
  if (!f)
    return;
  fprintf(f, "claim\t%s\t%s\n", s, fired ? "triggered" : "vacuous");
  fclose(f);
}

#define SZ_CLASSIFY_MAX 64
typedef struct {
  char *name;
  int yes;
  int no;
} SzClassify;

static SzClassify g_classify[SZ_CLASSIFY_MAX];
static int g_classify_n;

void sz_property_classify(SzString *name, int64_t hit) {
  const char *tr = getenv("SCUZZ_TESTRT");
  const char *s;
  int i;
  size_t n;
  char *copy;
  if (!tr || tr[0] != '1')
    return;
  s = name ? sz_string_cstr(name) : "";
  if (!s[0])
    return;
  for (i = 0; i < g_classify_n; i++) {
    if (strcmp(g_classify[i].name, s) == 0) {
      if (hit)
        g_classify[i].yes++;
      else
        g_classify[i].no++;
      sz_testrt_ui_idle_reset();
      return;
    }
  }
  if (g_classify_n >= SZ_CLASSIFY_MAX)
    return;
  n = strlen(s);
  copy = (char *)malloc(n + 1);
  if (!copy)
    sz_panic("timeline: out of memory");
  memcpy(copy, s, n + 1);
  g_classify[g_classify_n].name = copy;
  g_classify[g_classify_n].yes = hit ? 1 : 0;
  g_classify[g_classify_n].no = hit ? 0 : 1;
  g_classify_n++;
  sz_testrt_ui_idle_reset();
}

void sz_property_classify_flush(void) {
  const char *path = getenv("SCUZZ_CLASSIFY_DUMP");
  FILE *f;
  int i;
  if (!path || !path[0])
    return;
  f = fopen(path, "w");
  if (!f)
    return;
  for (i = 0; i < g_classify_n; i++)
    fprintf(f, "%s %d %d\n", g_classify[i].name, g_classify[i].yes,
            g_classify[i].no);
  fclose(f);
}

/* Session claims, always, eventually, and response thunks share this cap. */
#define SZ_SESSION_MAX 64
#define SZ_VERIFY_MAX 128
typedef struct {
  char *name;
  int64_t (*fn)(void);
  int held;
} SzSessionProp;

static SzSessionProp g_always[SZ_SESSION_MAX];
static int g_always_n;
static SzSessionProp g_eventually[SZ_SESSION_MAX];
static int g_eventually_n;
typedef struct {
  char *name;
  int64_t (*trigger)(void);
  int64_t (*response)(void);
} SzResponseProp;

static SzResponseProp g_response[SZ_SESSION_MAX];
static int g_response_n;

/* `fn` is a fn-pointer claim. `cfn` with `env` is a closure claim from the
 * evaluator probe. One of them is set. */
typedef struct {
  char *name;
  SzVerdict *(*fn)(void *);
  SzVerdict *(*cfn)(void *, void *);
  void *env;
} SzVerifyProp;

static SzVerifyProp g_verify[SZ_VERIFY_MAX];
static int g_verify_n;

typedef struct {
  char *name;
  SzVerdict *(*fn)(void *, void *);
  SzVerdict *(*cfn)(void *, void *);
  void *env;
} SzVerifyRel;

static SzVerifyRel g_verify_rel[SZ_VERIFY_MAX];
static int g_verify_rel_n;

typedef struct {
  char *signals;
  char *files;
  char *a11y;
  char *last_hit;
  char *hit;
  char *drive;
  char *effects;
  char *fibers;
  char *fault;
  int checkpoint;
} SzTlState;

static SzTlState *g_tl;
static int g_tl_n;
static int g_tl_cap;
static int g_tl_warned;
static char *g_last_drive;

typedef struct {
  int n;
  int fail_index;
  SzTlState *states;
} SzTimeline;

#define SZ_EFFECT_CAP 65536
static char g_effects[SZ_EFFECT_CAP];
static size_t g_effects_len;

typedef struct TlIntern {
  char *s;
  int rc;
  struct TlIntern *next;
} TlIntern;

static TlIntern *g_intern;

static char *tl_copy(const char *s) {
  size_t n;
  char *c;
  if (!s)
    s = "";
  n = strlen(s);
  c = (char *)malloc(n + 1);
  if (!c)
    sz_panic("timeline: out of memory");
  memcpy(c, s, n + 1);
  return c;
}

/* Intern identical observation strings so consecutive equal dumps share
 * one copy. tl_at is the algebra seam: claims never index g_tl directly. */
static char *tl_intern(const char *s) {
  TlIntern *p;
  size_t n;
  if (!s)
    s = "";
  for (p = g_intern; p; p = p->next) {
    if (strcmp(p->s, s) == 0) {
      p->rc += 1;
      return p->s;
    }
  }
  n = strlen(s);
  p = (TlIntern *)malloc(sizeof(TlIntern));
  if (!p)
    sz_panic("timeline: out of memory");
  p->s = (char *)malloc(n + 1);
  if (!p->s)
    sz_panic("timeline: out of memory");
  memcpy(p->s, s, n + 1);
  p->rc = 1;
  p->next = g_intern;
  g_intern = p;
  return p->s;
}

static void tl_intern_drop(char *s) {
  TlIntern **pp;
  if (!s)
    return;
  for (pp = &g_intern; *pp; pp = &(*pp)->next) {
    if ((*pp)->s != s)
      continue;
    (*pp)->rc -= 1;
    if ((*pp)->rc <= 0) {
      TlIntern *gone = *pp;
      *pp = gone->next;
      free(gone->s);
      free(gone);
    }
    return;
  }
}

static void tl_intern_drop_state(SzTlState *s) {
  tl_intern_drop(s->signals);
  tl_intern_drop(s->files);
  tl_intern_drop(s->a11y);
  tl_intern_drop(s->last_hit);
  tl_intern_drop(s->hit);
  tl_intern_drop(s->drive);
  tl_intern_drop(s->effects);
  tl_intern_drop(s->fibers);
  tl_intern_drop(s->fault);
}

static void tl_cat(char **buf, size_t *len, size_t *cap, const char *s,
                   size_t n);

/* Each line has a hex path and hex contents. */
static char *tl_file_line(const char *path, const char *data, size_t len) {
  SzString *p = sz_string_from_cstr(path);
  SzString *d = sz_string_from_bytes(data, len);
  SzString *ph = sz_hex_encode(p);
  SzString *dh = sz_hex_encode(d);
  size_t pn = (size_t)sz_string_len(ph);
  size_t dn = (size_t)sz_string_len(dh);
  char *line;
  if (pn > SIZE_MAX - dn - 2)
    sz_panic("timeline: file snapshot too large");
  line = (char *)malloc(pn + dn + 2);
  if (!line)
    sz_panic("timeline: out of memory");
  memcpy(line, sz_string_cstr(ph), pn);
  line[pn] = ' ';
  memcpy(line + pn + 1, sz_string_cstr(dh), dn);
  line[pn + dn + 1] = 0;
  sz_release(p);
  sz_release(d);
  sz_release(ph);
  sz_release(dh);
  return line;
}

static int tl_file_cmp(const void *a, const void *b) {
  const MemNode *aa = *(const MemNode *const *)a;
  const MemNode *bb = *(const MemNode *const *)b;
  return strcmp(aa->path, bb->path);
}

static char *tl_files_snapshot(void) {
  MemNode *node;
  MemNode **nodes;
  size_t n = 0, i = 0, len = 0, cap = 0;
  char *out = NULL;
  if (!g_fs_fake)
    return tl_copy("");
  for (node = g_fs; node; node = node->next)
    if (!node->is_dir)
      n++;
  if (!n)
    return tl_copy("");
  nodes = (MemNode **)malloc(n * sizeof(*nodes));
  if (!nodes)
    sz_panic("timeline: out of memory");
  for (node = g_fs; node; node = node->next)
    if (!node->is_dir)
      nodes[i++] = node;
  qsort(nodes, n, sizeof(*nodes), tl_file_cmp);
  for (i = 0; i < n; i++) {
    char *line = tl_file_line(nodes[i]->path, nodes[i]->data, nodes[i]->len);
    tl_cat(&out, &len, &cap, line, strlen(line));
    tl_cat(&out, &len, &cap, "\n", 1);
    free(line);
  }
  free(nodes);
  return out ? out : tl_copy("");
}

static uint64_t tl_hash_bytes(const void *p, size_t n) {
  const unsigned char *b = (const unsigned char *)p;
  uint64_t h = 1469598103934665603ULL;
  size_t i;
  for (i = 0; i < n; i++) {
    h ^= b[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static int tl_log_armed(void) {
  const char *tr = getenv("SCUZZ_TESTRT");
  const char *dump = getenv("SCUZZ_TIMELINE_DUMP");
  return (tr && tr[0] == '1') || (dump && dump[0]);
}

void sz_timeline_log_bytes(const char *op, const void *p, size_t n) {
  char line[160];
  int m;
  uint64_t h;
  if (!tl_log_armed() || !op || !op[0])
    return;
  h = n ? tl_hash_bytes(p, n) : 0;
  m = snprintf(line, sizeof line, "%s bytes=%lld hash=%016llx\n", op,
               (long long)n, (unsigned long long)h);
  if (m < 0)
    return;
  if ((size_t)m >= sizeof line)
    m = (int)sizeof line - 1;
  if (g_effects_len + (size_t)m >= SZ_EFFECT_CAP)
    return;
  memcpy(g_effects + g_effects_len, line, (size_t)m);
  g_effects_len += (size_t)m;
  g_effects[g_effects_len] = 0;
}

void sz_timeline_log_cstr(const char *op, const char *s) {
  const char *p = s ? s : "";
  sz_timeline_log_bytes(op, p, strlen(p));
}

static const char *tl_fault_kind_name(int k) {
  if (k == SZ_FAULT_FS)
    return "fs";
  if (k == SZ_FAULT_NET)
    return "net";
  if (k == SZ_FAULT_QUEUE)
    return "queue";
  return "none";
}

static const char *tl_fault_mode_name(int m) {
  if (m == SZ_FAULT_DROP)
    return "drop";
  if (m == SZ_FAULT_CORRUPT)
    return "corrupt";
  return "fail";
}

static void tl_fmt_fibers(char *buf, size_t cap) {
  int64_t live = 0;
  int64_t ready = 0;
  int64_t parked = 0;
  int64_t done = 0;
  sz_fiber_census(&live, &ready, &parked, &done);
  snprintf(buf, cap, "live=%lld ready=%lld parked=%lld done=%lld",
           (long long)live, (long long)ready, (long long)parked,
           (long long)done);
}

static void tl_fmt_fault(char *buf, size_t cap) {
  snprintf(buf, cap, "kind=%s n=%d mode=%s seed=%d storm=%d partial=%d after=%d",
           tl_fault_kind_name(g_fault_kind), g_fault_n,
           tl_fault_mode_name(g_fault_mode), g_fault_seed, g_fault_storm ? 1 : 0,
           g_fault_partial ? 1 : 0, g_fault_after ? 1 : 0);
}

static int tl_checkpoint_interval(void) {
  const char *s = getenv("SCUZZ_TIMELINE_CHECKPOINT");
  int n;
  if (!s || !s[0])
    return 0;
  n = atoi(s);
  return n < 0 ? 0 : n;
}

static void tl_effects_reset(void) {
  g_effects_len = 0;
  g_effects[0] = 0;
}

static void tl_free_states(void) {
  int i;
  for (i = 0; i < g_tl_n; i++)
    tl_intern_drop_state(&g_tl[i]);
  free(g_tl);
  g_tl = NULL;
  g_tl_n = 0;
  g_tl_cap = 0;
  g_tl_warned = 0;
  tl_effects_reset();
}

void sz_timeline_set_drive(const char *line) {
  free(g_last_drive);
  g_last_drive = tl_copy(line ? line : "");
  claim_drive_note(line);
}

static void tl_push(void) {
  SzString *dump;
  char fibers[96];
  char fault[96];
  int step;
  if (g_tl_n >= 1024) {
    if (!g_tl_warned) {
      fprintf(stderr, "scuzz: timeline capped at 1024 states\n");
      g_tl_warned = 1;
    }
    return;
  }
  if (g_tl_n >= g_tl_cap) {
    int ncap = g_tl_cap ? g_tl_cap * 2 : 16;
    SzTlState *nb = (SzTlState *)malloc((size_t)ncap * sizeof(SzTlState));
    if (!nb)
      sz_panic("timeline: out of memory");
    if (g_tl) {
      memcpy(nb, g_tl, (size_t)g_tl_n * sizeof(SzTlState));
      free(g_tl);
    }
    g_tl = nb;
    g_tl_cap = ncap;
  }
  dump = sz_signal_dump_json_string();
  g_tl[g_tl_n].signals = tl_intern(dump ? sz_string_cstr(dump) : "");
  if (dump)
    sz_string_free(dump);
  {
    char *files = tl_files_snapshot();
    g_tl[g_tl_n].files = tl_intern(files);
    free(files);
  }
  g_tl[g_tl_n].a11y = tl_intern(g_property_a11y);
  g_tl[g_tl_n].last_hit = tl_intern(g_property_last_hit);
  g_tl[g_tl_n].hit = tl_intern(g_hit_event ? g_hit_event : "");
  free(g_hit_event);
  g_hit_event = NULL;
  g_tl[g_tl_n].drive = tl_intern(g_last_drive);
  g_tl[g_tl_n].effects = tl_intern(g_effects);
  tl_fmt_fibers(fibers, sizeof fibers);
  tl_fmt_fault(fault, sizeof fault);
  g_tl[g_tl_n].fibers = tl_intern(fibers);
  g_tl[g_tl_n].fault = tl_intern(fault);
  step = tl_checkpoint_interval();
  g_tl[g_tl_n].checkpoint = (step <= 0) || (g_tl_n % step == 0);
  g_tl_n++;
  tl_effects_reset();
}

static void tl_restore(int i) {
  if (i < 0 || i >= g_tl_n) {
    g_replay = 0;
    return;
  }
  g_replay = 1;
  g_replay_a11y = g_tl[i].a11y;
  g_replay_last_hit = g_tl[i].last_hit;
  g_replay_signals = g_tl[i].signals;
}

static void tl_restore_clear(void) {
  g_replay = 0;
  g_replay_a11y = NULL;
  g_replay_last_hit = NULL;
  g_replay_signals = NULL;
}

int sz_timeline_replaying(void) { return g_replay; }

/* The signals observation of a timeline state is the typed session schema
 * v=2 signals array: `[{"id":N,"type":"int|str|list|value","name":"...",
 * "value":...}]`. Readers find the entry by `type` and `name`. */

static int tl_json_str_eq(SzAdt *j, const char *key, const char *want) {
  SzString *k = sz_string_from_cstr(key);
  SzString *d = sz_string_from_cstr("");
  SzString *got = sz_json_get_str(j, k, d);
  int out = got && strcmp(sz_string_cstr(got), want) == 0;
  if (got)
    sz_release(got);
  sz_release(d);
  sz_release(k);
  return out;
}

static SzAdt *tl_json_value(SzAdt *ent) {
  SzString *k = sz_string_from_cstr("value");
  SzList *got = sz_json_get(ent, k);
  SzAdt *out = sz_list_is_empty(got) ? NULL : (SzAdt *)sz_list_head(got);
  sz_release(got);
  sz_release(k);
  return out;
}

/* First signals entry with `type` = `kind` and `name` = `name`, else NULL.
 * `hold` keeps the parsed document alive for the returned borrow. */
static SzAdt *tl_sig_entry(const char *dump, const char *kind,
                           const char *name, SzAdt **hold) {
  SzString *doc;
  SzAdt *parsed, *arr, *out = NULL;
  SzList *xs, *items;
  *hold = NULL;
  if (!dump || !name || !name[0])
    return NULL;
  doc = sz_string_from_cstr(dump);
  parsed = sz_json_parse(doc);
  sz_release(doc);
  if (!parsed || sz_adt_tag(parsed) != 1) {
    if (parsed)
      sz_release(parsed);
    return NULL;
  }
  arr = (SzAdt *)sz_adt_payload(parsed);
  if (!arr || sz_json_is_arr(arr) != 1) {
    sz_release(parsed);
    return NULL;
  }
  items = sz_json_arr(arr);
  for (xs = items; xs && !sz_list_is_empty(xs); xs = sz_list_tail(xs)) {
    SzAdt *ent = (SzAdt *)sz_list_head(xs);
    if (tl_json_str_eq(ent, "type", kind) &&
        tl_json_str_eq(ent, "name", name)) {
      out = ent;
      break;
    }
  }
  sz_release(items);
  if (!out) {
    sz_release(parsed);
    return NULL;
  }
  *hold = parsed;
  return out;
}

static void tl_missing(const char *name) {
  char *buf = NULL;
  size_t len = 0, cap = 0;
  sz_dump_append(&buf, &len, &cap, "missing signal ");
  sz_dump_append(&buf, &len, &cap, name && name[0] ? name : "(empty)");
  sz_panic(buf); /* noreturn: buf dies with the process */
}

static int64_t tl_parse_signal_int(const char *dump, const char *name) {
  SzAdt *hold, *ent = tl_sig_entry(dump, "int", name, &hold);
  int64_t out;
  if (!ent)
    tl_missing(name);
  out = sz_json_int_or(tl_json_value(ent), 0);
  sz_release(hold);
  return out;
}

static SzString *tl_parse_signal_str(const char *dump, const char *name) {
  SzAdt *hold, *ent = tl_sig_entry(dump, "str", name, &hold);
  SzString *d, *out;
  if (!ent)
    tl_missing(name);
  d = sz_string_from_cstr("");
  out = sz_json_str_or(tl_json_value(ent), d);
  sz_release(d);
  sz_release(hold);
  return out;
}

/* v=2 encodes every list payload as an array. */
static int64_t tl_parse_signal_list_len(const char *dump, const char *name) {
  SzAdt *hold, *ent = tl_sig_entry(dump, "list", name, &hold);
  SzAdt *value;
  SzList *xs;
  int64_t out = 0;
  if (!ent)
    tl_missing(name);
  value = tl_json_value(ent);
  if (value && sz_json_is_arr(value) == 1) {
    xs = sz_json_arr(value);
    out = (int64_t)sz_list_len(xs);
    sz_release(xs);
  }
  sz_release(hold);
  return out;
}

/* String element at `index`. A non-string element is "". */
static SzString *tl_parse_signal_list_at(const char *dump, const char *name,
                                         int64_t index) {
  SzAdt *hold, *ent = tl_sig_entry(dump, "list", name, &hold);
  SzAdt *value;
  SzList *got;
  SzString *d, *out;
  if (!ent)
    tl_missing(name);
  value = tl_json_value(ent);
  got = value ? sz_json_at(value, index) : NULL;
  if (!got || sz_list_is_empty(got)) {
    if (got)
      sz_release(got);
    sz_release(hold);
    return sz_string_from_cstr("");
  }
  d = sz_string_from_cstr("");
  out = sz_json_str_or((SzAdt *)sz_list_head(got), d);
  sz_release(d);
  sz_release(got);
  sz_release(hold);
  return out;
}

int64_t sz_timeline_replay_signal_int(const char *name) {
  return tl_parse_signal_int(g_replay_signals, name);
}

SzString *sz_timeline_replay_signal_str(const char *name) {
  return tl_parse_signal_str(g_replay_signals, name);
}

int64_t sz_timeline_replay_signal_list_len(const char *name) {
  return tl_parse_signal_list_len(g_replay_signals, name);
}

SzString *sz_timeline_replay_signal_list_at(const char *name, int64_t index) {
  return tl_parse_signal_list_at(g_replay_signals, name, index);
}

static SzTlState *tl_at(void *tl, int64_t i) {
  SzTimeline *t = (SzTimeline *)tl;
  if (!t || i < 0 || i >= t->n)
    return NULL;
  return &t->states[i];
}

int64_t sz_timeline_len(void *tl) {
  SzTimeline *t = (SzTimeline *)tl;
  return t ? t->n : 0;
}

int64_t sz_timeline_signal_int(void *tl, int64_t i, SzString *name) {
  SzTlState *s = tl_at(tl, i);
  return s ? tl_parse_signal_int(s->signals, name ? sz_string_cstr(name) : "")
           : 0;
}

int64_t sz_timeline_signal_list_len(void *tl, int64_t i, SzString *name) {
  SzTlState *s = tl_at(tl, i);
  return s ? tl_parse_signal_list_len(s->signals,
                                      name ? sz_string_cstr(name) : "")
           : 0;
}

/* 1 when the `str` signal `name` holds `needle`. An empty needle is true
 * when the value is empty. */
int64_t sz_timeline_signal_str_has(void *tl, int64_t i, SzString *name,
                                   SzString *needle) {
  SzTlState *s = tl_at(tl, i);
  const char *n = needle ? sz_string_cstr(needle) : "";
  SzString *val;
  int64_t hit;
  if (!s || !s->signals)
    return 0;
  val = tl_parse_signal_str(s->signals, name ? sz_string_cstr(name) : "");
  hit = !n[0] ? (sz_string_cstr(val)[0] == '\0' ? 1 : 0)
              : (strstr(sz_string_cstr(val), n) != NULL ? 1 : 0);
  sz_string_free(val);
  return hit;
}

int64_t sz_timeline_file_text_is(void *tl, int64_t i, SzString *path,
                                  SzString *text) {
  SzTlState *state;
  char *normalized;
  char *wanted;
  const char *line;
  size_t len;
  int64_t found = 0;
  /* The evaluator reads a hit through a one-newline path. That path is not a file. */
  if (path && sz_string_len(path) == 1 && sz_string_cstr(path)[0] == '\n')
    return sz_timeline_hit(tl, i, text);
  state = tl_at(tl, i);
  if (!state || !state->files || !path || !text ||
      strlen(sz_string_cstr(path)) != (size_t)sz_string_len(path))
    return 0;
  normalized = canon_path(sz_string_cstr(path));
  if (!normalized)
    return 0;
  wanted = tl_file_line(normalized, sz_string_cstr(text),
                        (size_t)sz_string_len(text));
  sz_free(normalized);
  len = strlen(wanted);
  line = state->files;
  while (*line) {
    const char *end = strchr(line, '\n');
    size_t n = end ? (size_t)(end - line) : strlen(line);
    if (n == len && memcmp(line, wanted, len) == 0) {
      found = 1;
      break;
    }
    if (!end)
      break;
    line = end + 1;
  }
  free(wanted);
  return found;
}

static const char *tl_file_contents(SzTlState *state, const char *prefix,
                                    size_t prefix_len, size_t *len) {
  const char *line = state->files;
  if (!line)
    return NULL;
  while (*line) {
    const char *end = strchr(line, '\n');
    size_t n = end ? (size_t)(end - line) : strlen(line);
    if (n >= prefix_len && memcmp(line, prefix, prefix_len) == 0) {
      *len = n - prefix_len;
      return line + prefix_len;
    }
    if (!end)
      break;
    line = end + 1;
  }
  return NULL;
}

int64_t sz_timeline_file_same(void *tl, int64_t a, int64_t b,
                              SzString *path) {
  SzTlState *before = tl_at(tl, a);
  SzTlState *after = tl_at(tl, b);
  char *normalized, *prefix;
  const char *left, *right;
  size_t left_len = 0, right_len = 0;
  int64_t same;
  if (!before || !after || !path ||
      strlen(sz_string_cstr(path)) != (size_t)sz_string_len(path))
    return 0;
  normalized = canon_path(sz_string_cstr(path));
  if (!normalized)
    return 0;
  prefix = tl_file_line(normalized, "", 0);
  left = tl_file_contents(before, prefix, strlen(prefix), &left_len);
  right = tl_file_contents(after, prefix, strlen(prefix), &right_len);
  if (left && right)
    same = left_len == right_len && memcmp(left, right, left_len) == 0;
  else if (left || right)
    same = 0;
  else {
    /* The snapshot holds files only. A live directory is not a same file;
     * a path missing at both states is the same. */
    MemNode *dir = g_fs_fake ? fs_find(normalized) : NULL;
    same = dir && dir->is_dir ? 0 : 1;
  }
  sz_free(normalized);
  free(prefix);
  return same;
}

int64_t sz_timeline_a11y_has(void *tl, int64_t i, SzString *needle) {
  SzTlState *s = tl_at(tl, i);
  const char *n = needle ? sz_string_cstr(needle) : "";
  if (!s || !s->a11y || !n[0])
    return 0;
  return strstr(s->a11y, n) != NULL ? 1 : 0;
}

int64_t sz_timeline_last_hit_has(void *tl, int64_t i, SzString *needle) {
  SzTlState *s = tl_at(tl, i);
  const char *n = needle ? sz_string_cstr(needle) : "";
  if (!s || !s->last_hit || !n[0])
    return 0;
  return strstr(s->last_hit, n) != NULL ? 1 : 0;
}

int64_t sz_timeline_hit(void *tl, int64_t i, SzString *needle) {
  SzTlState *s = tl_at(tl, i);
  const char *n = needle ? sz_string_cstr(needle) : "";
  if (!s || !s->hit || !n[0])
    return 0;
  return strstr(s->hit, n) != NULL ? 1 : 0;
}

static int64_t tl_field_has(const char *field, SzString *needle) {
  const char *n = needle ? sz_string_cstr(needle) : "";
  if (!field || !n[0])
    return 0;
  return strstr(field, n) != NULL ? 1 : 0;
}

int64_t sz_timeline_drive_has(void *tl, int64_t i, SzString *needle) {
  SzTlState *s = tl_at(tl, i);
  return s ? tl_field_has(s->drive, needle) : 0;
}

int64_t sz_timeline_effect_has(void *tl, int64_t i, SzString *needle) {
  SzTlState *s = tl_at(tl, i);
  return s ? tl_field_has(s->effects, needle) : 0;
}

int64_t sz_timeline_effect_count(void *tl, int64_t i) {
  SzTlState *s = tl_at(tl, i);
  const char *p;
  int64_t n = 0;
  if (!s || !s->effects || !s->effects[0])
    return 0;
  p = s->effects;
  while (*p) {
    if (*p == '\n')
      n += 1;
    p += 1;
  }
  if (s->effects[0] && s->effects[strlen(s->effects) - 1] != '\n')
    n += 1;
  return n;
}

static int64_t tl_parse_labeled(const char *dump, const char *key) {
  const char *p;
  if (!dump || !key)
    return 0;
  p = strstr(dump, key);
  if (!p)
    return 0;
  return (int64_t)atoll(p + strlen(key));
}

int64_t sz_timeline_fiber_live(void *tl, int64_t i) {
  SzTlState *s = tl_at(tl, i);
  return s ? tl_parse_labeled(s->fibers, "live=") : 0;
}

int64_t sz_timeline_fiber_ready(void *tl, int64_t i) {
  SzTlState *s = tl_at(tl, i);
  return s ? tl_parse_labeled(s->fibers, "ready=") : 0;
}

int64_t sz_timeline_fiber_parked(void *tl, int64_t i) {
  SzTlState *s = tl_at(tl, i);
  return s ? tl_parse_labeled(s->fibers, "parked=") : 0;
}

int64_t sz_timeline_fiber_done(void *tl, int64_t i) {
  SzTlState *s = tl_at(tl, i);
  return s ? tl_parse_labeled(s->fibers, "done=") : 0;
}

int64_t sz_timeline_fault_kind_has(void *tl, int64_t i, SzString *needle) {
  SzTlState *s = tl_at(tl, i);
  return s ? tl_field_has(s->fault, needle) : 0;
}

int64_t sz_timeline_fault_n(void *tl, int64_t i) {
  SzTlState *s = tl_at(tl, i);
  return s ? tl_parse_labeled(s->fault, "n=") : 0;
}

int64_t sz_timeline_checkpoint(void *tl, int64_t i) {
  SzTlState *s = tl_at(tl, i);
  return s && s->checkpoint ? 1 : 0;
}

int64_t sz_timeline_nearest_checkpoint(void *tl, int64_t i) {
  SzTimeline *t = (SzTimeline *)tl;
  int j;
  int n;
  if (!t || t->n <= 0)
    return -1;
  n = t->n;
  if (i >= n)
    i = n - 1;
  if (i < 0)
    i = 0;
  for (j = (int)i; j >= 0; j--) {
    if (t->states[j].checkpoint)
      return j;
  }
  for (j = (int)i; j < n; j++) {
    if (t->states[j].checkpoint)
      return j;
  }
  return -1;
}

static void tl_compact_states(SzTlState *states, int *n) {
  int i;
  int w = 0;
  int cap = *n;
  for (i = 0; i < cap; i++) {
    if (!states[i].checkpoint) {
      tl_intern_drop_state(&states[i]);
      continue;
    }
    if (w != i)
      states[w] = states[i];
    w += 1;
  }
  *n = w;
}

void sz_timeline_compact(void) {
  int n = g_tl_n;
  if (!g_tl || n <= 0)
    return;
  tl_compact_states(g_tl, &n);
  g_tl_n = n;
}

void sz_timeline_compact_loaded(void *tl) {
  SzTimeline *t = (SzTimeline *)tl;
  int i;
  int w = 0;
  if (!t || t->n <= 0)
    return;
  for (i = 0; i < t->n; i++) {
    if (!t->states[i].checkpoint) {
      free(t->states[i].signals);
      free(t->states[i].files);
      free(t->states[i].a11y);
      free(t->states[i].last_hit);
      free(t->states[i].hit);
      free(t->states[i].drive);
      free(t->states[i].effects);
      free(t->states[i].fibers);
      free(t->states[i].fault);
      continue;
    }
    if (w != i)
      t->states[w] = t->states[i];
    w += 1;
  }
  t->n = w;
}

void sz_timeline_replay_from(int64_t i) {
  int j;
  if (i < 0 || i >= g_tl_n) {
    tl_restore_clear();
    return;
  }
  for (j = (int)i; j >= 0; j--) {
    if (g_tl[j].checkpoint) {
      tl_restore(j);
      return;
    }
  }
  tl_restore((int)i);
}

int64_t sz_timeline_forall(void *tl, SzListPred pred, void *env) {
  SzTimeline *t = (SzTimeline *)tl;
  int i;
  if (!t || !pred)
    return 1;
  for (i = 0; i < t->n; i++) {
    void *box = sz_box_i64((int64_t)i);
    int64_t ok = pred(box, env);
    sz_release(box);
    if (!ok) {
      t->fail_index = i;
      return 0;
    }
  }
  return 1;
}

int64_t sz_timeline_exists(void *tl, SzListPred pred, void *env) {
  SzTimeline *t = (SzTimeline *)tl;
  int i;
  if (!t || !pred)
    return 0;
  for (i = 0; i < t->n; i++) {
    void *box = sz_box_i64((int64_t)i);
    int64_t ok = pred(box, env);
    sz_release(box);
    if (ok)
      return 1;
  }
  t->fail_index = t->n > 0 ? t->n - 1 : 0;
  return 0;
}

/* Timeline.fold: walk every state in order. fn takes (acc, boxed index) and
 * returns the next model. Same pair shape as sz_list_fold_left. */
void *sz_timeline_fold(void *tl, void *z, SzListMapFn fn, void *env) {
  SzTimeline *t = (SzTimeline *)tl;
  void *acc;
  int i;
  if (!fn)
    sz_panic("sz_timeline_fold(null fn)");
  sz_retain(z);
  acc = z;
  if (!t)
    return acc;
  for (i = 0; i < t->n; i++) {
    void *box = sz_box_i64((int64_t)i);
    SzPair *pack = sz_pair_new(acc, box);
    void *next = fn(pack, env);
    sz_release(box);
    sz_release(pack);
    sz_release(acc);
    acc = next;
  }
  return acc;
}

SzVerdict *sz_verdict_ok(void) {
  static SzVerdict ok = {1, -1, NULL};
  return &ok;
}

typedef struct SzVerdictNode {
  SzVerdict verdict;
  char *owned_why;
  struct SzVerdictNode *next;
} SzVerdictNode;

static SzVerdictNode *g_verdicts;

static void verdicts_free(void) {
  while (g_verdicts) {
    SzVerdictNode *next = g_verdicts->next;
    free(g_verdicts->owned_why);
    free(g_verdicts);
    g_verdicts = next;
  }
}

SzVerdict *sz_verdict_fail(int64_t index, const char *why) {
  /* Plain malloc: judge-side memory must not perturb app heap accounting. */
  SzVerdictNode *n = (SzVerdictNode *)malloc(sizeof(SzVerdictNode));
  if (!n)
    sz_panic("verdict: out of memory");
  n->owned_why = why ? tl_copy(why) : NULL;
  n->verdict.valid = 0;
  n->verdict.index = index;
  n->verdict.why = n->owned_why;
  n->next = g_verdicts;
  g_verdicts = n;
  return &n->verdict;
}

SzVerdict *sz_verdict_and(SzVerdict *a, SzVerdict *b) {
  if (a && !a->valid)
    return a;
  return b;
}

SzVerdict *sz_verdict_or(SzVerdict *a, SzVerdict *b) {
  if (a && a->valid)
    return a;
  return b;
}

SzVerdict *sz_verdict_every(void *tl, void *fnp, void *envp) {
  SzTimeline *t = (SzTimeline *)tl;
  SzListPred pred = (SzListPred)fnp;
  int i;
  if (!t || !pred)
    return sz_verdict_ok();
  for (i = 0; i < t->n; i++) {
    void *box = sz_box_i64((int64_t)i);
    int64_t ok = pred(box, envp);
    sz_release(box);
    if (!ok)
      return sz_verdict_fail(i, "predicate false at this state");
  }
  return sz_verdict_ok();
}

SzVerdict *sz_verdict_any(void *tl, void *fnp, void *envp) {
  SzTimeline *t = (SzTimeline *)tl;
  SzListPred pred = (SzListPred)fnp;
  int i;
  if (t && pred) {
    for (i = 0; i < t->n; i++) {
      void *box = sz_box_i64((int64_t)i);
      int64_t ok = pred(box, envp);
      sz_release(box);
      if (ok)
        return sz_verdict_ok();
    }
  }
  return sz_verdict_fail(t && t->n > 0 ? t->n - 1 : 0,
                         "no state satisfied the predicate");
}

static int tl_a11y_empty(SzTlState *s) {
  const char *p;
  if (!s || !s->a11y)
    return 1;
  for (p = s->a11y; *p; p++) {
    if (*p != ' ' && *p != '\n' && *p != '\r' && *p != '\t')
      return 0;
  }
  return 1;
}

/* Fold: the needle stays visible in the a11y dump at every state that has a
 * view tree. Setup states before Ui.run have no a11y. They do not fail this
 * fold. */
SzVerdict *sz_verdict_always_has(void *tl, SzString *needle) {
  SzTimeline *t = (SzTimeline *)tl;
  int i;
  if (!t)
    return sz_verdict_ok();
  for (i = 0; i < t->n; i++) {
    SzTlState *s = tl_at(tl, i);
    if (tl_a11y_empty(s))
      continue;
    if (!sz_timeline_a11y_has(tl, i, needle))
      return sz_verdict_fail(i, "needle not visible at this state");
  }
  return sz_verdict_ok();
}

/* Fold: once a hit lands, the needle shows in the a11y dump at that state or
 * a later one. A timeline with no hit stays valid. */
SzVerdict *sz_verdict_after_hit(void *tl, SzString *hit, SzString *needle) {
  SzTimeline *t = (SzTimeline *)tl;
  int hits = 0;
  int i;
  int j;
  if (!t)
    return sz_verdict_ok();
  for (i = 0; i < t->n; i++) {
    if (!sz_timeline_last_hit_has(tl, i, hit))
      continue;
    hits = 1;
    for (j = i; j < t->n; j++) {
      if (sz_timeline_a11y_has(tl, j, needle)) {
        trigger_note(hit, 1);
        return sz_verdict_ok();
      }
    }
  }
  trigger_note(hit, hits);
  if (!hits)
    return sz_verdict_ok();
  return sz_verdict_fail(t->n > 0 ? t->n - 1 : 0,
                         "hit never showed the needle");
}

SzVerdict *sz_verdict_step_every(void *tl, void *fnp, void *envp) {
  SzTimeline *t = (SzTimeline *)tl;
  SzListPred pred = (SzListPred)fnp;
  int i;
  if (!t || !pred || t->n < 2)
    return sz_verdict_ok();
  for (i = 1; i < t->n; i++) {
    void *before = sz_box_i64((int64_t)(i - 1));
    void *after = sz_box_i64((int64_t)i);
    SzPair *pair = sz_pair_new(before, after);
    int64_t ok;
    sz_release(before);
    sz_release(after);
    ok = pred(pair, envp);
    sz_release(pair);
    if (!ok)
      return sz_verdict_fail(i, "consecutive states failed the relation");
  }
  return sz_verdict_ok();
}

SzVerdict *sz_verdict_on_hit(void *tl, SzString *hit, void *fnp, void *envp) {
  SzTimeline *t = (SzTimeline *)tl;
  SzListPred pred = (SzListPred)fnp;
  int hits = 0;
  int i;
  if (!t || !pred)
    return sz_verdict_ok();
  for (i = 1; i < t->n; i++) {
    void *before;
    void *after;
    SzPair *pair;
    int64_t ok;
    if (!sz_timeline_last_hit_has(tl, i, hit))
      continue;
    if (sz_timeline_last_hit_has(tl, i - 1, hit))
      continue;
    hits = 1;
    before = sz_box_i64((int64_t)(i - 1));
    after = sz_box_i64((int64_t)i);
    pair = sz_pair_new(before, after);
    sz_release(before);
    sz_release(after);
    ok = pred(pair, envp);
    sz_release(pair);
    if (!ok) {
      trigger_note(hit, 1);
      return sz_verdict_fail(i, "on-hit relation failed");
    }
  }
  trigger_note(hit, hits);
  return sz_verdict_ok();
}

#define SZ_TIMELINE_DUMP_VERSION 3

static void tl_fputs_block(FILE *f, const char *s) {
  fputs(s ? s : "", f);
  if (s && s[0] && s[strlen(s) - 1] != '\n')
    fputc('\n', f);
}

static void tl_dump_file(void) {
  const char *path = getenv("SCUZZ_TIMELINE_DUMP");
  FILE *f;
  int i;
  if (!path || !path[0])
    return;
  f = fopen(path, "w");
  if (!f)
    return;
  fprintf(f, "# timeline v=%d n=%d\n", SZ_TIMELINE_DUMP_VERSION, g_tl_n);
  for (i = 0; i < g_tl_n; i++) {
    fprintf(f, "--- %d checkpoint=%d\n", i, g_tl[i].checkpoint ? 1 : 0);
    fprintf(f, "last_hit:\n%s\n", g_tl[i].last_hit ? g_tl[i].last_hit : "");
    fprintf(f, "hit:\n%s\n", g_tl[i].hit ? g_tl[i].hit : "");
    fprintf(f, "drive:\n%s\n", g_tl[i].drive ? g_tl[i].drive : "");
    fprintf(f, "signals:\n");
    tl_fputs_block(f, g_tl[i].signals);
    fprintf(f, "a11y:\n");
    tl_fputs_block(f, g_tl[i].a11y);
    fprintf(f, "effects:\n");
    tl_fputs_block(f, g_tl[i].effects);
    fprintf(f, "fibers:\n%s\n", g_tl[i].fibers ? g_tl[i].fibers : "");
    fprintf(f, "fault:\n%s\n", g_tl[i].fault ? g_tl[i].fault : "");
    fprintf(f, "files:\n");
    tl_fputs_block(f, g_tl[i].files);
  }
  fclose(f);
}

/* --- Dump loader and relation judge (SCUZZ_JUDGE_REL) ---------------------- */

static void verdict_msg(char *buf, size_t cap, const char *name,
                        const SzVerdict *v);

static char *tl_read_all(const char *path) {
  FILE *f = fopen(path, "rb");
  long n;
  char *buf;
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
    sz_panic("timeline: out of memory");
  }
  n = (long)fread(buf, 1, (size_t)n, f);
  fclose(f);
  buf[n] = 0;
  return buf;
}

static char *tl_copy_n(const char *s, size_t n) {
  char *c = (char *)malloc(n + 1);
  if (!c)
    sz_panic("timeline: out of memory");
  memcpy(c, s, n);
  c[n] = 0;
  return c;
}

static void tl_cat(char **buf, size_t *len, size_t *cap, const char *s,
                   size_t n) {
  if (*len + n + 1 > *cap) {
    size_t ncap = *cap ? *cap : 64;
    char *nb;
    while (*len + n + 1 > ncap)
      ncap *= 2;
    nb = (char *)malloc(ncap);
    if (!nb)
      sz_panic("timeline: out of memory");
    if (*buf) {
      memcpy(nb, *buf, *len);
      free(*buf);
    }
    *buf = nb;
    *cap = ncap;
  }
  memcpy(*buf + *len, s, n);
  *len += n;
  (*buf)[*len] = 0;
}

typedef struct {
  const char *cur;
} SzTlScan;

/* Next line without its newline. 0 at EOF. */
static int tl_scan_line(SzTlScan *s, const char **start, size_t *len) {
  const char *nl;
  if (!s->cur || !*s->cur)
    return 0;
  nl = strchr(s->cur, '\n');
  if (!nl) {
    *start = s->cur;
    *len = strlen(s->cur);
    s->cur += *len;
    return 1;
  }
  *start = s->cur;
  *len = (size_t)(nl - s->cur);
  s->cur = nl + 1;
  return 1;
}

static int tl_scan_peek(SzTlScan *s, const char *prefix) {
  return s->cur && strncmp(s->cur, prefix, strlen(prefix)) == 0;
}

static int tl_expect(SzTlScan *scan, const char *want) {
  const char *line;
  size_t len;
  if (!tl_scan_line(scan, &line, &len))
    return 0;
  return len == strlen(want) && strncmp(line, want, len) == 0;
}

void sz_timeline_free(void *tl) {
  SzTimeline *t = (SzTimeline *)tl;
  int i;
  if (!t)
    return;
  for (i = 0; i < t->n; i++) {
    free(t->states[i].signals);
    free(t->states[i].files);
    free(t->states[i].a11y);
    free(t->states[i].last_hit);
    free(t->states[i].hit);
    free(t->states[i].drive);
    free(t->states[i].effects);
    free(t->states[i].fibers);
    free(t->states[i].fault);
  }
  free(t->states);
  free(t);
}

static int tl_scan_block(SzTlScan *scan, const char *stop1, const char *stop2,
                         char **out) {
  char *buf = NULL;
  size_t len = 0, cap = 0;
  while (!tl_scan_peek(scan, stop1) &&
         !(stop2 && tl_scan_peek(scan, stop2))) {
    const char *line;
    size_t n;
    if (!tl_scan_line(scan, &line, &n))
      break;
    tl_cat(&buf, &len, &cap, line, n);
    tl_cat(&buf, &len, &cap, "\n", 1);
  }
  *out = buf;
  return 1;
}

/* Omitted observation blocks represent empty observations. */
void *sz_timeline_load(const char *path) {
  char *buf = tl_read_all(path);
  SzTlScan scan;
  const char *line;
  size_t len;
  char hdr[64];
  int v = -1;
  int n = -1;
  int i;
  SzTimeline *t;
  if (!buf) {
    fprintf(stderr, "scuzz: judge: cannot read %s\n", path ? path : "?");
    return NULL;
  }
  scan.cur = buf;
  if (!tl_scan_line(&scan, &line, &len) || len >= sizeof hdr) {
    fprintf(stderr, "scuzz: judge: %s: missing timeline header\n", path);
    free(buf);
    return NULL;
  }
  memcpy(hdr, line, len);
  hdr[len] = 0;
  if (sscanf(hdr, "# timeline v=%d n=%d", &v, &n) != 2 ||
      v != SZ_TIMELINE_DUMP_VERSION ||
      n < 0) {
    fprintf(stderr, "scuzz: judge: %s: expected timeline v=%d dump\n", path,
            SZ_TIMELINE_DUMP_VERSION);
    free(buf);
    return NULL;
  }
  t = (SzTimeline *)malloc(sizeof(SzTimeline));
  if (!t)
    sz_panic("timeline: out of memory");
  t->n = n;
  t->fail_index = -1;
  t->states = (SzTlState *)calloc((size_t)(n > 0 ? n : 1), sizeof(SzTlState));
  if (!t->states)
    sz_panic("timeline: out of memory");
  for (i = 0; i < n; i++) {
    char *sig = NULL;
    char *a11y = NULL;
    size_t alen = 0, acap = 0;
    int ck = 1;
    int idx = -1;
    if (!tl_scan_line(&scan, &line, &len) || len < 4 ||
        strncmp(line, "--- ", 4) != 0)
      goto malformed;
    if (sscanf(line, "--- %d checkpoint=%d", &idx, &ck) != 2) {
      ck = 1;
      sscanf(line, "--- %d", &idx);
    }
    (void)idx;
    t->states[i].checkpoint = ck ? 1 : 0;
    if (!tl_expect(&scan, "last_hit:"))
      goto malformed;
    if (!tl_scan_line(&scan, &line, &len))
      goto malformed;
    t->states[i].last_hit = tl_copy_n(line, len);
    if (tl_scan_peek(&scan, "hit:")) {
      if (!tl_expect(&scan, "hit:"))
        goto malformed;
      if (!tl_scan_line(&scan, &line, &len))
        goto malformed;
      t->states[i].hit = tl_copy_n(line, len);
    } else
      t->states[i].hit = tl_copy("");
    if (!tl_expect(&scan, "drive:"))
      goto malformed;
    if (!tl_scan_line(&scan, &line, &len))
      goto malformed;
    t->states[i].drive = tl_copy_n(line, len);
    if (!tl_expect(&scan, "signals:"))
      goto malformed;
    if (!tl_scan_block(&scan, "a11y:", NULL, &sig))
      goto malformed;
    if (!tl_expect(&scan, "a11y:"))
      goto malformed_sig;
    while (!tl_scan_peek(&scan, "files:") && !tl_scan_peek(&scan, "--- ") && !tl_scan_peek(&scan, "effects:") &&
           !tl_scan_peek(&scan, "fibers:") && !tl_scan_peek(&scan, "fault:") &&
           tl_scan_line(&scan, &line, &len)) {
      tl_cat(&a11y, &alen, &acap, line, len);
      tl_cat(&a11y, &alen, &acap, "\n", 1);
    }
    t->states[i].signals = sig ? sig : tl_copy("");
    t->states[i].a11y = a11y ? a11y : tl_copy("");
    t->states[i].files = tl_copy("");
    t->states[i].effects = tl_copy("");
    t->states[i].fibers = tl_copy("");
    t->states[i].fault = tl_copy("");
    if (tl_scan_peek(&scan, "effects:")) {
      char *eff = NULL;
      size_t elen = 0, ecap = 0;
      if (!tl_expect(&scan, "effects:"))
        goto malformed;
      while (!tl_scan_peek(&scan, "files:") && !tl_scan_peek(&scan, "fibers:") && !tl_scan_peek(&scan, "fault:") &&
             !tl_scan_peek(&scan, "--- ") && tl_scan_line(&scan, &line, &len)) {
        tl_cat(&eff, &elen, &ecap, line, len);
        tl_cat(&eff, &elen, &ecap, "\n", 1);
      }
      free(t->states[i].effects);
      t->states[i].effects = eff ? eff : tl_copy("");
    }
    if (tl_scan_peek(&scan, "fibers:")) {
      char *fib = NULL;
      size_t flen = 0, fcap = 0;
      if (!tl_expect(&scan, "fibers:"))
        goto malformed;
      while (!tl_scan_peek(&scan, "files:") && !tl_scan_peek(&scan, "fault:") && !tl_scan_peek(&scan, "--- ") &&
             tl_scan_line(&scan, &line, &len)) {
        tl_cat(&fib, &flen, &fcap, line, len);
        tl_cat(&fib, &flen, &fcap, "\n", 1);
      }
      free(t->states[i].fibers);
      t->states[i].fibers = fib ? fib : tl_copy("");
    }
    if (tl_scan_peek(&scan, "fault:")) {
      char *flt = NULL;
      size_t qlen = 0, qcap = 0;
      if (!tl_expect(&scan, "fault:"))
        goto malformed;
      while (!tl_scan_peek(&scan, "files:") && !tl_scan_peek(&scan, "--- ") && tl_scan_line(&scan, &line, &len)) {
        tl_cat(&flt, &qlen, &qcap, line, len);
        tl_cat(&flt, &qlen, &qcap, "\n", 1);
      }
      free(t->states[i].fault);
      t->states[i].fault = flt ? flt : tl_copy("");
    }
    if (tl_scan_peek(&scan, "files:")) {
      char *files = NULL;
      if (!tl_expect(&scan, "files:"))
        goto malformed;
      tl_scan_block(&scan, "--- ", NULL, &files);
      free(t->states[i].files);
      t->states[i].files = files ? files : tl_copy("");
    }
    continue;
  malformed_sig:
    free(sig);
    free(a11y);
  malformed:
    fprintf(stderr, "scuzz: judge: %s: malformed dump at state %d\n", path, i);
    t->n = i;
    sz_timeline_free(t);
    free(buf);
    return NULL;
  }
  free(buf);
  return t;
}

static SzVerdict *verify_rel_call(SzVerifyRel *r, void *a, void *b) {
  SzPair *pair;
  SzVerdict *v;
  if (r->fn)
    return r->fn(a, b);
  pair = sz_pair_new(a, b);
  v = r->cfn(pair, r->env);
  sz_release(pair);
  return v;
}

int sz_judge_rel_main(const char *spec) {
  char *copy;
  char *comma;
  SzTimeline *a;
  SzTimeline *b;
  int i;
  int fails = 0;
  if (!spec)
    spec = "";
  copy = tl_copy(spec);
  comma = strchr(copy, ',');
  if (!comma) {
    fprintf(stderr, "scuzz: judge: SCUZZ_JUDGE_REL expects <a.txt>,<b.txt>\n");
    free(copy);
    return 2;
  }
  *comma = 0;
  a = (SzTimeline *)sz_timeline_load(copy);
  b = (SzTimeline *)sz_timeline_load(comma + 1);
  if (!a || !b) {
    sz_timeline_free(a);
    sz_timeline_free(b);
    free(copy);
    return 2;
  }
  if (g_verify_rel_n == 0)
    printf("scuzz: judge: no relation claims registered\n");
  for (i = 0; i < g_verify_rel_n; i++) {
    SzVerdict *v;
    char msg[256];
    if (!g_verify_rel[i].fn && !g_verify_rel[i].cfn)
      continue;
    v = verify_rel_call(&g_verify_rel[i], a, b);
    if (!v || v->valid)
      continue;
    verdict_msg(msg, sizeof msg, g_verify_rel[i].name, v);
    fprintf(stderr, "scuzz: %s\n", msg);
    fails++;
  }
  verdicts_free();
  sz_timeline_free(a);
  sz_timeline_free(b);
  free(copy);
  return fails ? 1 : 0;
}

static int tl_str_diff(const char *a, const char *b) {
  if (!a)
    a = "";
  if (!b)
    b = "";
  return strcmp(a, b) != 0;
}

static int g_varied_flushed;

void sz_timeline_varied_flush(void) {
  const char *path = getenv("SCUZZ_STATE_VARIED_DUMP");
  FILE *f;
  int i;
  int sig = 0;
  int a11y = 0;
  int hit = 0;
  int drive = 0;
  int effects = 0;
  int files = 0;
  int fibers = 0;
  int fault = 0;
  if (!path || !path[0] || g_varied_flushed)
    return;
  for (i = 1; i < g_tl_n; i++) {
    if (tl_str_diff(g_tl[i].signals, g_tl[0].signals))
      sig = 1;
    if (tl_str_diff(g_tl[i].a11y, g_tl[0].a11y))
      a11y = 1;
    if (tl_str_diff(g_tl[i].last_hit, g_tl[0].last_hit))
      hit = 1;
    if (tl_str_diff(g_tl[i].drive, g_tl[0].drive))
      drive = 1;
    if (tl_str_diff(g_tl[i].files, g_tl[0].files))
      files = 1;
    if (tl_str_diff(g_tl[i].effects, g_tl[0].effects))
      effects = 1;
    if (tl_str_diff(g_tl[i].fibers, g_tl[0].fibers))
      fibers = 1;
    if (tl_str_diff(g_tl[i].fault, g_tl[0].fault))
      fault = 1;
  }
  f = fopen(path, "a");
  if (!f)
    return;
  if (sig)
    fputs("signals\n", f);
  if (a11y)
    fputs("a11y\n", f);
  if (hit)
    fputs("last_hit\n", f);
  if (drive)
    fputs("drive\n", f);
  if (effects)
    fputs("effects\n", f);
  if (files)
    fputs("files\n", f);
  if (fibers)
    fputs("fibers\n", f);
  if (fault)
    fputs("fault\n", f);
  fclose(f);
  g_varied_flushed = 1;
}

static void session_register(SzSessionProp *tab, int *n, SzString *name,
                             void *fn) {
  const char *s = name ? sz_string_cstr(name) : "";
  size_t len;
  char *copy;
  if (!fn || !s[0])
    return;
  if (*n >= SZ_SESSION_MAX)
    sz_panic("sz_property session: too many thunks");
  len = strlen(s);
  copy = (char *)sz_alloc(len + 1);
  memcpy(copy, s, len + 1);
  tab[*n].name = copy;
  tab[*n].fn = (int64_t(*)(void))fn;
  tab[*n].held = 0;
  *n += 1;
}

void sz_property_always_register(SzString *name, void *fn) {
  session_register(g_always, &g_always_n, name, fn);
}

void sz_property_eventually_register(SzString *name, void *fn) {
  session_register(g_eventually, &g_eventually_n, name, fn);
}
void sz_property_response_register(SzString *name, void *trigger_fn,
                                   void *response_fn) {
  const char *s = name ? sz_string_cstr(name) : "";
  size_t len;
  char *copy;
  if (!trigger_fn || !response_fn || !s[0])
    return;
  if (g_response_n >= SZ_SESSION_MAX)
    sz_panic("sz_property session: too many thunks");
  len = strlen(s);
  copy = (char *)sz_alloc(len + 1);
  memcpy(copy, s, len + 1);
  g_response[g_response_n].name = copy;
  g_response[g_response_n].trigger = (int64_t(*)(void))trigger_fn;
  g_response[g_response_n].response = (int64_t(*)(void))response_fn;
  g_response_n++;
}

void sz_verify_register(const char *name, SzVerdict *(*fn)(void *)) {
  const char *s = name ? name : "";
  size_t len;
  char *copy;
  if (!fn || !s[0])
    return;
  if (g_verify_n >= SZ_VERIFY_MAX)
    sz_panic("sz_property session: too many verify predicates");
  len = strlen(s);
  copy = (char *)sz_alloc(len + 1);
  memcpy(copy, s, len + 1);
  g_verify[g_verify_n].name = copy;
  g_verify[g_verify_n].fn = fn;
  g_verify_n++;
}

void sz_verify_register_rel(const char *name, SzVerdict *(*fn)(void *, void *)) {
  const char *s = name ? name : "";
  size_t len;
  char *copy;
  if (!fn || !s[0])
    return;
  if (g_verify_rel_n >= SZ_VERIFY_MAX)
    sz_panic("sz_property session: too many verify relations");
  len = strlen(s);
  copy = (char *)sz_alloc(len + 1);
  memcpy(copy, s, len + 1);
  g_verify_rel[g_verify_rel_n].name = copy;
  g_verify_rel[g_verify_rel_n].fn = fn;
  g_verify_rel_n++;
}

SzIo *sz_fuzz_verify(SzString *name, void *fn, void *env) {
  const char *s = name ? sz_string_cstr(name) : "";
  if (fn && s[0]) {
    if (g_verify_n >= SZ_VERIFY_MAX)
      sz_panic("sz_property session: too many verify predicates");
    g_verify[g_verify_n].name = sz_strdup(s);
    g_verify[g_verify_n].fn = NULL;
    g_verify[g_verify_n].cfn = (SzVerdict * (*)(void *, void *)) fn;
    sz_retain(env);
    g_verify[g_verify_n].env = env;
    g_verify_n++;
  }
  return sz_io_pure(NULL);
}

SzIo *sz_fuzz_verify_rel(SzString *name, void *fn, void *env) {
  const char *s = name ? sz_string_cstr(name) : "";
  if (fn && s[0]) {
    if (g_verify_rel_n >= SZ_VERIFY_MAX)
      sz_panic("sz_property session: too many verify relations");
    g_verify_rel[g_verify_rel_n].name = sz_strdup(s);
    g_verify_rel[g_verify_rel_n].fn = NULL;
    g_verify_rel[g_verify_rel_n].cfn = (SzVerdict * (*)(void *, void *)) fn;
    sz_retain(env);
    g_verify_rel[g_verify_rel_n].env = env;
    g_verify_rel_n++;
  }
  return sz_io_pure(NULL);
}

/* Keys hit before the probe arms coverage wait here, one entry per key, and
 * flush when it arms. A key the evaluator hits while it registers setup,
 * drivers, and claims lands in the same dump as a key hit inside the probe. */
static char **g_fuzz_wait;
static size_t g_fuzz_wait_n;
static size_t g_fuzz_wait_cap;
static int g_fuzz_armed;

/* Comparison distance per site: the smallest |a - b| this probe saw. */
typedef struct {
  char *site;
  size_t site_len;
  int64_t d;
  size_t next;
} SzDist;
static SzDist *g_dist;
static size_t g_dist_n;
static size_t g_dist_cap;
static size_t g_dist_buckets[1024];

static void fuzz_dist_record(const char *body) {
  const char *colon = strrchr(body, ':');
  size_t len;
  int64_t d;
  size_t i, bucket;
  if (!colon || colon == body || !colon[1])
    return;
  d = strtoll(colon + 1, NULL, 10);
  len = (size_t)(colon - body);
  bucket = tl_hash_bytes(body, len) % 1024;
  for (size_t entry = g_dist_buckets[bucket]; entry;
       entry = g_dist[entry - 1].next) {
    i = entry - 1;
    if (g_dist[i].site_len == len && !memcmp(g_dist[i].site, body, len)) {
      if (d < g_dist[i].d)
        g_dist[i].d = d;
      return;
    }
  }
  if (g_dist_n == g_dist_cap) {
    size_t cap = g_dist_cap ? g_dist_cap * 2 : 64;
    SzDist *next = (SzDist *)sz_alloc(cap * sizeof(SzDist));
    if (g_dist_n)
      memcpy(next, g_dist, g_dist_n * sizeof(SzDist));
    if (g_dist)
      sz_free(g_dist);
    g_dist = next;
    g_dist_cap = cap;
  }
  g_dist[g_dist_n].site = (char *)sz_alloc(len + 1);
  memcpy(g_dist[g_dist_n].site, body, len);
  g_dist[g_dist_n].site[len] = 0;
  g_dist[g_dist_n].site_len = len;
  g_dist[g_dist_n].d = d;
  g_dist[g_dist_n].next = g_dist_buckets[bucket];
  g_dist_buckets[bucket] = g_dist_n + 1;
  g_dist_n++;
}

static void fuzz_dist_clear(void) {
  size_t i;
  for (i = 0; i < g_dist_n; i++)
    sz_free(g_dist[i].site);
  g_dist_n = 0;
  memset(g_dist_buckets, 0, sizeof g_dist_buckets);
}

/* Overwrite SCUZZ_DISTANCE_DUMP with `site d` lines. The file holds the
 * last drive in the script. An empty file means that drive saw no comparison. */
static void fuzz_dist_flush(void) {
  const char *path = getenv("SCUZZ_DISTANCE_DUMP");
  FILE *f;
  size_t i;
  if (!path || !path[0])
    return;
  f = fopen(path, "w");
  if (!f)
    return;
  for (i = 0; i < g_dist_n; i++)
    fprintf(f, "%s %lld\n", g_dist[i].site, (long long)g_dist[i].d);
  fclose(f);
}

void sz_fuzz_hit(SzString *key) {
  const char *s = key ? sz_string_cstr(key) : "";
  if (!s[0])
    return;
  if (!strncmp(s, "dist:", 5)) {
    fuzz_dist_record(s + 5);
    return;
  }
  if (!strncmp(s, "seed:", 5)) {
    static char saved[64];
    static int had;
    const char *old;
    if (!s[5]) {
      if (had) {
        if (saved[0])
          setenv("SCUZZ_SCHED_SEED", saved, 1);
        else
          unsetenv("SCUZZ_SCHED_SEED");
        had = 0;
      }
      return;
    }
    if (!had) {
      old = getenv("SCUZZ_SCHED_SEED");
      if (old)
        snprintf(saved, sizeof saved, "%s", old);
      else
        saved[0] = 0;
      had = 1;
    }
    setenv("SCUZZ_SCHED_SEED", s + 5, 1);
    return;
  }
  if (g_fuzz_armed) {
    sz_coverage_hit_key(s);
    return;
  }
  for (size_t i = 0; i < g_fuzz_wait_n; i++)
    if (!strcmp(g_fuzz_wait[i], s))
      return;
  if (g_fuzz_wait_n == g_fuzz_wait_cap) {
    size_t cap = g_fuzz_wait_cap ? g_fuzz_wait_cap * 2 : 64;
    char **next = (char **)sz_alloc(cap * sizeof(char *));
    if (g_fuzz_wait_n)
      memcpy(next, g_fuzz_wait, g_fuzz_wait_n * sizeof(char *));
    if (g_fuzz_wait)
      sz_free(g_fuzz_wait);
    g_fuzz_wait = next;
    g_fuzz_wait_cap = cap;
  }
  g_fuzz_wait[g_fuzz_wait_n++] = sz_strdup(s);
}

static void fuzz_arm_coverage(void) {
  size_t i;
  sz_coverage_own_off();
  g_fuzz_armed = 1;
  for (i = 0; i < g_fuzz_wait_n; i++) {
    sz_coverage_hit_key(g_fuzz_wait[i]);
    sz_free(g_fuzz_wait[i]);
  }
  if (g_fuzz_wait)
    sz_free(g_fuzz_wait);
  g_fuzz_wait = NULL;
  g_fuzz_wait_n = 0;
  g_fuzz_wait_cap = 0;
}

/* Copy every SCUZZ_EV_<name>=<value> to SCUZZ_<name>. The parent sets probe
 * env under the EV prefix so the evaluator process itself runs live. */
static void fuzz_probe_env(void) {
  extern char **environ;
  char **e;
  size_t n = 0;
  char **names = NULL;
  size_t i;
  for (e = environ; e && *e; e++)
    if (strncmp(*e, "SCUZZ_EV_", 9) == 0)
      n++;
  if (!n)
    return;
  names = (char **)sz_alloc(n * sizeof(char *));
  i = 0;
  for (e = environ; e && *e; e++)
    if (strncmp(*e, "SCUZZ_EV_", 9) == 0)
      names[i++] = sz_strdup(*e);
  for (i = 0; i < n; i++) {
    char *eq = strchr(names[i], '=');
    if (eq) {
      char key[256];
      *eq = 0;
      snprintf(key, sizeof key, "SCUZZ_%s", names[i] + 9);
      setenv(key, eq + 1, 1);
    }
    sz_free(names[i]);
  }
  sz_free(names);
}

/* Probe server request: `KEY=VALUE` lines become `SCUZZ_KEY` in the forked
 * child, so one server process runs many probes with different env. */
static void fuzz_probe_request(const char *path) {
  FILE *f = fopen(path, "r");
  char *line = NULL;
  size_t cap = 0;
  ssize_t length;
  if (!f)
    sz_panic("cannot open probe request");
  while ((length = getline(&line, &cap, f)) >= 0) {
    char key[300];
    char *eq = strchr(line, '=');
    if (length && line[length - 1] == '\n')
      line[--length] = 0;
    if (!eq || eq == line)
      continue;
    *eq = 0;
    if (snprintf(key, sizeof key, "SCUZZ_%s", line) >= (int)sizeof key)
      sz_panic("probe request key exceeds limit");
    if (setenv(key, eq + 1, 1) != 0)
      sz_panic("cannot set probe request value");
  }
  free(line);
  if (ferror(f)) {
    fclose(f);
    sz_panic("cannot read probe request");
  }
  if (fclose(f) != 0)
    sz_panic("cannot close probe request");
}

static void fuzz_probe_child_limits(void) {
  sz_panic_exit();
#if defined(__linux__)
  {
    struct rlimit rl;
    rl.rlim_cur = 512u * 1024u * 1024u;
    rl.rlim_max = rl.rlim_cur;
    setrlimit(RLIMIT_AS, &rl);
  }
#endif
}

static void fuzz_probe_child_log(void) {
  const char *log = getenv("SCUZZ_PROBE_LOG");
  int fd = open(log && log[0] ? log : "/dev/null",
                O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd >= 0) {
    dup2(fd, STDOUT_FILENO);
    dup2(fd, STDERR_FILENO);
    if (fd > STDERR_FILENO)
      close(fd);
  }
}

/* Clear setup, drivers, and claims after a forked probe so the server
 * registers them again for the next one. */
static void fuzz_regs_reset(void);
static void verify_clear(void);

/* An empty-script probe keeps the measured deadline.
 * A drive or UI script keeps the 20-second deadline. */
static long fuzz_probe_deadline_ms(const char *path) {
  FILE *f;
  char *line = NULL;
  size_t cap = 0;
  ssize_t length;
  int script = 0;
  if (!path || !path[0])
    return 1250000;
  f = fopen(path, "r");
  if (!f)
    return 1250000;
  while ((length = getline(&line, &cap, f)) >= 0) {
    if (length && line[length - 1] == '\n')
      line[--length] = 0;
    if ((strncmp(line, "DRIVE_SCRIPT=", 13) == 0 && line[13] != 0) ||
        (strncmp(line, "UI_SCRIPT=", 10) == 0 && line[10] != 0))
      script = 1;
  }
  free(line);
  fclose(f);
  return script ? 20000 : 1250000;
}

/* Parent side of a forked probe: wait under the probe deadline. */
static int fuzz_probe_wait(pid_t pid, long deadline_ms) {
  struct timespec nap;
  struct timespec t0;
  int status = 0;
  nap.tv_sec = 0;
  nap.tv_nsec = 2 * 1000 * 1000;
  if (deadline_ms < 1)
    deadline_ms = 1250000;
  if (clock_gettime(CLOCK_MONOTONIC, &t0) != 0)
    return 1;
  for (;;) {
    struct timespec now;
    long waited_ms;
    pid_t w = waitpid(pid, &status, WNOHANG);
    if (w == pid)
      break;
    if (w < 0 && errno != EINTR)
      return 1;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
      return 1;
    waited_ms = (now.tv_sec - t0.tv_sec) * 1000 +
                (now.tv_nsec - t0.tv_nsec) / 1000000;
    if (waited_ms >= deadline_ms) {
      kill(pid, SIGKILL);
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
      return 124;
    }
    nanosleep(&nap, NULL);
  }
  if (WIFEXITED(status))
    return WEXITSTATUS(status);
  if (WIFSIGNALED(status))
    return 128 + WTERMSIG(status);
  return 1;
}

static void *fuzz_probe_run(SzIo *program);

static void *fuzz_probe_thunk(void *env) {
  SzIo *program = (SzIo *)env;
  const char *req = getenv("SCUZZ_EV_REQUEST");
  pid_t pid;
  int code;
  char msg[64];
  if (!req || !req[0]) {
    fuzz_probe_env();
    return fuzz_probe_run(program);
  }
  fflush(stdout);
  fflush(stderr);
  pid = fork();
  if (pid < 0)
    return sz_string_from_cstr("probe fork failed");
  if (pid == 0) {
    void *out;
    fuzz_probe_child_limits();
    fuzz_probe_env();
    fuzz_probe_request(req);
    fuzz_probe_child_log();
    out = fuzz_probe_run(program);
    if (out)
      fprintf(stderr, "scuzz: probe failed: %s\n",
              sz_string_cstr((SzString *)out));
    fflush(stdout);
    fflush(stderr);
    _exit(out ? 1 : 0);
  }
  code = fuzz_probe_wait(pid, fuzz_probe_deadline_ms(req));
  fuzz_regs_reset();
  if (code == 0)
    return NULL;
  snprintf(msg, sizeof msg, "probe exit %d", code);
  return sz_string_from_cstr(msg);
}

static void *fuzz_probe_run(SzIo *program) {
  const char *tr;
  const char *ds;
  void *out = NULL;
  void *outer = sz_sched_detach();
  g_probe_nested = outer != NULL;
  sz_coverage_env_refresh();
  fuzz_arm_coverage();
  sz_testrt_oracles_refresh();
  tr = getenv("SCUZZ_TESTRT");
  if (tr && tr[0] == '1')
    sz_testrt_install();
  sz_testrt_fault_hold();
  sz_sched_picks_probe_reset();
  sz_scenario_run_setup();
  sz_testrt_fault_release();
  ds = getenv("SCUZZ_DRIVE_SCRIPT");
  if (ds && ds[0]) {
    sz_driver_run_script(ds);
    sz_property_session_end();
  } else {
    SzIoResult r;
    sz_sched_set_pick_name("main");
    sz_retain(program);
    r = sz_io_unsafe_run(program);
    if (!r.ok) {
      sz_property_reject_error(r.error);
      out = sz_string_from_cstr(r.error ? sz_string_cstr(r.error->message)
                                        : "unknown");
      if (r.error)
        sz_error_free(r.error);
    } else {
      sz_release(r.value);
      sz_property_session_end();
    }
  }
  sz_property_sometimes_flush();
  sz_timeline_varied_flush();
  sz_property_classify_flush();
  sz_timeline_claim_flush();
  fuzz_dist_flush();
  sz_sched_attach(outer);
  return out;
}

static SzIo *fuzz_probe_after(void *value, void *env) {
  SzIo *out;
  (void)env;
  if (!value)
    return sz_io_pure(NULL);
  out = sz_io_fail_cstr(sz_string_cstr((SzString *)value));
  sz_release(value);
  return out;
}

SzIo *sz_fuzz_probe(SzIo *program) {
  SzIo *delay;
  SzIo *out;
  if (!program)
    sz_panic("sz_fuzz_probe(null)");
  delay = sz_io_delay(fuzz_probe_thunk, program);
  out = sz_io_flatmap(delay, fuzz_probe_after, NULL);
  sz_release(delay);
  return out;
}

int sz_property_session_armed(void) {
  return g_always_n > 0 || g_eventually_n > 0 || g_response_n > 0 ||
         g_verify_n > 0;
}

void sz_property_session_step(void) {
  const char *tr = getenv("SCUZZ_TESTRT");
  if (!tr || tr[0] != '1')
    return;
  tl_push();
}

/* A clean script pump records only when the observation changed. */
int sz_timeline_idle_needs_record(void) {
  SzString *dump;
  char *files;
  char fibers[96];
  char fault[96];
  const char *signals;
  int need = 0;
  if (!tl_log_armed())
    return 0;
  if (g_tl_n <= 0 || g_effects_len > 0)
    return 1;
  dump = sz_signal_dump_json_string();
  files = tl_files_snapshot();
  signals = dump ? sz_string_cstr(dump) : "";
  tl_fmt_fibers(fibers, sizeof fibers);
  tl_fmt_fault(fault, sizeof fault);
  if (!g_tl[g_tl_n - 1].signals || strcmp(g_tl[g_tl_n - 1].signals, signals) != 0)
    need = 1;
  else if (!g_tl[g_tl_n - 1].files ||
           strcmp(g_tl[g_tl_n - 1].files, files ? files : "") != 0)
    need = 1;
  else if (!g_tl[g_tl_n - 1].fibers || strcmp(g_tl[g_tl_n - 1].fibers, fibers) != 0)
    need = 1;
  else if (!g_tl[g_tl_n - 1].fault || strcmp(g_tl[g_tl_n - 1].fault, fault) != 0)
    need = 1;
  if (dump)
    sz_string_free(dump);
  free(files);
  return need;
}

/* Record a trailing effect before signal values go back. The claim reads
 * that state. A later flush sees an empty effect log. */
void sz_property_session_flush(void) {
  const char *tr = getenv("SCUZZ_TESTRT");
  if (!tr || tr[0] != '1')
    return;
  if (g_effects_len > 0)
    tl_push();
}

static void claim_fail(const char *kind, const char *name, int idx) {
  char buf[256];
  snprintf(buf, sizeof buf, "%s failed: %s at state %d", kind,
           name ? name : "?", idx);
  fprintf(stderr, "scuzz: %s\n", buf);
  rejection_record(buf);
  sz_panic(buf);
}
static void verdict_msg(char *buf, size_t cap, const char *name,
                        const SzVerdict *v) {
  const char *nm = name ? name : "?";
  if (v->index >= 0) {
    if (v->why)
      snprintf(buf, cap, "claim %s rejected at state %lld: %s", nm,
               (long long)v->index, v->why);
    else
      snprintf(buf, cap, "claim %s rejected at state %lld", nm,
               (long long)v->index);
  } else {
    if (v->why)
      snprintf(buf, cap, "claim %s rejected: %s", nm, v->why);
    else
      snprintf(buf, cap, "claim %s rejected", nm);
  }
}

static void claim_fail_verdict(const char *name, const SzVerdict *v) {
  char buf[256];
  verdict_msg(buf, sizeof buf, name, v);
  verdicts_free();
  fprintf(stderr, "scuzz: %s\n", buf);
  rejection_record(buf);
  sz_panic(buf);
}

void sz_property_session_end(void) {
  const char *tr = getenv("SCUZZ_TESTRT");
  const char *compact;
  int i;
  int j;
  int last;
  SzTimeline frozen;
  if (!tr || tr[0] != '1')
    return;
  if (g_effects_len > 0)
    tl_push();
  compact = getenv("SCUZZ_TIMELINE_COMPACT");
  if (compact && compact[0] == '1')
    sz_timeline_compact();
  tl_dump_file();
  sz_timeline_varied_flush();
  last = g_tl_n > 0 ? g_tl_n - 1 : 0;
  for (i = 0; i < g_always_n; i++) {
    for (j = 0; j < g_tl_n; j++) {
      tl_restore(j);
      if (g_always[i].fn && g_always[i].fn())
        continue;
      claim_fail("always", g_always[i].name, j);
    }
  }
  for (i = 0; i < g_eventually_n; i++) {
    int held = 0;
    for (j = 0; j < g_tl_n; j++) {
      tl_restore(j);
      if (g_eventually[i].fn && g_eventually[i].fn()) {
        held = 1;
        break;
      }
    }
    if (!held)
      claim_fail("eventually", g_eventually[i].name, last);
  }
  for (i = 0; i < g_response_n; i++) {
    int trig = -1;
    int held = 0;
    for (j = 0; j < g_tl_n; j++) {
      tl_restore(j);
      if (g_response[i].trigger && g_response[i].trigger()) {
        trig = j;
        break;
      }
    }
    if (trig < 0)
      continue;
    sometimes_record(g_response[i].name ? g_response[i].name : "?");
    for (j = trig; j < g_tl_n; j++) {
      tl_restore(j);
      if (g_response[i].response && g_response[i].response()) {
        held = 1;
        break;
      }
    }
    if (!held)
      claim_fail("response", g_response[i].name, last);
  }
  frozen.n = g_tl_n;
  frozen.fail_index = -1;
  frozen.states = g_tl;
  for (i = 0; i < g_verify_n; i++) {
    SzVerdict *v;
    if (!g_verify[i].fn && !g_verify[i].cfn)
      continue;
    v = g_verify[i].fn ? g_verify[i].fn(&frozen)
                       : g_verify[i].cfn(&frozen, g_verify[i].env);
    {
      const char *path = getenv("SCUZZ_CLAIM_DUMP");
      FILE *f = path && path[0] ? fopen(path, "a") : NULL;
      if (f) {
        fprintf(f, "checked\t%s\n", g_verify[i].name);
        fclose(f);
      }
    }
    if (!v || v->valid)
      continue;
    claim_fail_verdict(g_verify[i].name, v);
  }
  verdicts_free();
  tl_restore_clear();
}

void sz_property_session_reset(void) {
  int i;
  for (i = 0; i < g_always_n; i++) {
    if (g_always[i].name)
      sz_free(g_always[i].name);
    g_always[i].name = NULL;
    g_always[i].fn = NULL;
    g_always[i].held = 0;
  }
  g_always_n = 0;
  for (i = 0; i < g_eventually_n; i++) {
    if (g_eventually[i].name)
      sz_free(g_eventually[i].name);
    g_eventually[i].name = NULL;
    g_eventually[i].fn = NULL;
    g_eventually[i].held = 0;
  }
  g_eventually_n = 0;
  for (i = 0; i < g_response_n; i++) {
    if (g_response[i].name)
      sz_free(g_response[i].name);
    g_response[i].name = NULL;
    g_response[i].trigger = NULL;
    g_response[i].response = NULL;
  }
  g_response_n = 0;
  verify_clear();
  verdicts_free();
  tl_free_states();
  free(g_last_drive);
  g_last_drive = NULL;
  free(g_hit_event);
  g_hit_event = NULL;
  tl_restore_clear();
  g_varied_flushed = 0;
}

static void verify_clear(void) {
  int i;
  for (i = 0; i < g_verify_n; i++) {
    if (g_verify[i].name)
      sz_free(g_verify[i].name);
    sz_release(g_verify[i].env);
    g_verify[i].name = NULL;
    g_verify[i].fn = NULL;
    g_verify[i].cfn = NULL;
    g_verify[i].env = NULL;
  }
  g_verify_n = 0;
  for (i = 0; i < g_verify_rel_n; i++) {
    if (g_verify_rel[i].name)
      sz_free(g_verify_rel[i].name);
    sz_release(g_verify_rel[i].env);
    g_verify_rel[i].name = NULL;
    g_verify_rel[i].fn = NULL;
    g_verify_rel[i].cfn = NULL;
    g_verify_rel[i].env = NULL;
  }
  g_verify_rel_n = 0;
}

typedef struct {
  char *name;
  int nargs;
  int kind; /* 0=Int, 1=String, 2=Bool (i64 0/1) */
  void *fn;
  int closure; /* 1: fn(List[String], env) from the evaluator probe */
  void *env;
} SzDriver;

static SzDriver *g_drivers;
static size_t g_drivers_n;
static size_t g_drivers_cap;

static void driver_add(const char *s, int64_t nargs, int64_t kind, void *fn,
                       int closure, void *env);

void sz_driver_register(SzString *name, int64_t nargs, int64_t kind, void *fn) {
  driver_add(name ? sz_string_cstr(name) : "", nargs, kind, fn, 0, NULL);
}

SzIo *sz_fuzz_driver(SzString *name, int64_t nargs, void *fn, void *env) {
  driver_add(name ? sz_string_cstr(name) : "", nargs, 0, fn, 1, env);
  return sz_io_pure(NULL);
}

static void driver_add(const char *s, int64_t nargs, int64_t kind, void *fn,
                       int closure, void *env) {
  size_t n;
  char *copy;
  if (!fn || !s[0])
    return;
  if (g_drivers_n == g_drivers_cap) {
    SzDriver *grown;
    size_t cap;
    if (g_drivers_cap > SIZE_MAX / sizeof(SzDriver) / 2)
      sz_panic("sz_driver_register: table size overflow");
    cap = g_drivers_cap ? g_drivers_cap * 2 : 16;
    grown = (SzDriver *)sz_alloc(cap * sizeof(SzDriver));
    if (g_drivers_n)
      memcpy(grown, g_drivers, g_drivers_n * sizeof(SzDriver));
    sz_free(g_drivers);
    g_drivers = grown;
    g_drivers_cap = cap;
  }
  n = strlen(s);
  copy = (char *)sz_alloc(n + 1);
  memcpy(copy, s, n + 1);
  g_drivers[g_drivers_n].name = copy;
  g_drivers[g_drivers_n].nargs = (int)nargs;
  g_drivers[g_drivers_n].kind = (int)kind;
  g_drivers[g_drivers_n].fn = fn;
  g_drivers[g_drivers_n].closure = closure;
  sz_retain(env);
  g_drivers[g_drivers_n].env = env;
  g_drivers_n++;
}

static void fuzz_regs_reset(void) {
  size_t i;
  for (i = 0; i < g_drivers_n; i++) {
    sz_free(g_drivers[i].name);
    sz_release(g_drivers[i].env);
  }
  g_drivers_n = 0;
  verify_clear();
  fuzz_dist_clear();
  sz_release(g_scenario_setup_io);
  g_scenario_setup_io = NULL;
}

static SzDriver *sz_driver_find(const char *name) {
  size_t i;
  for (i = 0; i < g_drivers_n; i++) {
    if (strcmp(g_drivers[i].name, name) == 0)
      return &g_drivers[i];
  }
  return NULL;
}

static int64_t sz_driver_kind_at(int64_t packed, int i) {
  int j;
  int64_t p = 1;
  for (j = 0; j < i; j++)
    p *= 4;
  return (packed / p) % 4;
}

#define SZ_DRIVE_INNER 192

static int sz_drive_copy_range(const char *src, size_t n, char *out, int cap) {
  if (!out || cap <= 0)
    return 0;
  if (n >= (size_t)cap)
    n = (size_t)cap - 1;
  memcpy(out, src, n);
  out[n] = 0;
  return 1;
}

/* Advance past a quoted drive token region: from the opening quote to just
 * past the closing quote, honoring backslash escapes. */
static const char *sz_drive_skip_quote(const char *p) {
  p++;
  while (*p) {
    if (*p == '\\' && p[1]) {
      p += 2;
      continue;
    }
    if (*p == '"')
      return p + 1;
    p++;
  }
  return p;
}

SzString *sz_drive_str(const char *tok) {
  size_t n, i, k;
  char *out;
  SzString *s;
  if (!tok || tok[0] != '"')
    return sz_string_from_cstr(tok ? tok : "");
  n = strlen(tok);
  out = (char *)malloc(n + 1);
  if (!out)
    sz_panic("drive: out of memory");
  i = 1;
  k = 0;
  while (tok[i] && tok[i] != '"') {
    if (tok[i] == '\\' && tok[i + 1]) {
      char e = tok[i + 1];
      if (e == 'n')
        out[k++] = '\n';
      else if (e == 't')
        out[k++] = '\t';
      else if (e == 'r')
        out[k++] = '\r';
      else
        out[k++] = e;
      i += 2;
    } else {
      out[k++] = tok[i++];
    }
  }
  out[k] = 0;
  s = sz_string_from_cstr(out);
  free(out);
  return s;
}

int sz_drive_uncons(const char *tok, const char *name, char *inner, int cap) {
  size_t nlen;
  const char *p;
  int depth;
  if (!tok || !name)
    return 0;
  nlen = strlen(name);
  if (strncmp(tok, name, nlen) != 0)
    return 0;
  if (tok[nlen] == 0) {
    if (inner && cap > 0)
      inner[0] = 0;
    return 1;
  }
  if (tok[nlen] != '(')
    return 0;
  p = tok + nlen + 1;
  depth = 0;
  while (*p) {
    if (*p == '"') {
      p = sz_drive_skip_quote(p);
      continue;
    }
    if (*p == '(' || *p == '[')
      depth++;
    else if (*p == ')' || *p == ']') {
      if (depth == 0) {
        if (*p != ')')
          return 0;
        if (p[1] != 0)
          return 0;
        return sz_drive_copy_range(tok + nlen + 1, (size_t)(p - (tok + nlen + 1)),
                                   inner, cap);
      }
      depth--;
    }
    p++;
  }
  return 0;
}

int sz_drive_uncons_list(const char *tok, char *inner, int cap) {
  const char *p;
  int depth;
  if (!tok || tok[0] != '[')
    return 0;
  p = tok + 1;
  depth = 0;
  while (*p) {
    if (*p == '"') {
      p = sz_drive_skip_quote(p);
      continue;
    }
    if (*p == '(' || *p == '[')
      depth++;
    else if (*p == ')' || *p == ']') {
      if (depth == 0) {
        if (*p != ']')
          return 0;
        if (p[1] != 0)
          return 0;
        return sz_drive_copy_range(tok + 1, (size_t)(p - (tok + 1)), inner, cap);
      }
      depth--;
    }
    p++;
  }
  return 0;
}

int64_t sz_drive_nfields(const char *inner) {
  int64_t n;
  int depth;
  int i;
  if (!inner || !inner[0])
    return 0;
  n = 1;
  depth = 0;
  for (i = 0; inner[i]; i++) {
    if (inner[i] == '"') {
      const char *q = sz_drive_skip_quote(inner + i);
      i = (int)(q - inner) - 1;
      continue;
    }
    if (inner[i] == '(' || inner[i] == '[')
      depth++;
    else if ((inner[i] == ')' || inner[i] == ']') && depth > 0)
      depth--;
    else if (inner[i] == ',' && depth == 0)
      n++;
  }
  return n;
}

int sz_drive_field(const char *inner, int64_t idx, char *out, int cap) {
  int64_t cur = 0;
  int depth = 0;
  int i = 0;
  int start = 0;
  if (!inner || !out || cap <= 0 || idx < 0)
    return 0;
  out[0] = 0;
  while (inner[i]) {
    if (inner[i] == '"') {
      const char *q = sz_drive_skip_quote(inner + i);
      i = (int)(q - inner);
      continue;
    }
    if (inner[i] == '(' || inner[i] == '[')
      depth++;
    else if ((inner[i] == ')' || inner[i] == ']') && depth > 0)
      depth--;
    else if (inner[i] == ',' && depth == 0) {
      if (cur == idx)
        return sz_drive_copy_range(inner + start, (size_t)(i - start), out, cap);
      cur++;
      start = i + 1;
    }
    i++;
  }
  if (cur == idx)
    return sz_drive_copy_range(inner + start, (size_t)(i - start), out, cap);
  return 0;
}

int64_t sz_drive_parse_int(const char *tok) {
  if (!tok || !tok[0])
    return 0;
  return (int64_t)strtoll(tok, NULL, 10);
}

int64_t sz_drive_parse_bool(const char *tok) {
  if (!tok)
    return 0;
  if (strcmp(tok, "true") == 0 || strcmp(tok, "1") == 0)
    return 1;
  return 0;
}

/* Split a drive line into encoded tokens. A quoted region (with backslash
 * escapes) groups across spaces; tokens keep their quotes. */
static int sz_driver_split_rest(const char *rest, char tok[][1024], int maxn) {
  int n = 0;
  int i = 0;
  while (rest[i] && n < maxn) {
    int k = 0;
    int q = 0;
    while (rest[i] == ' ' || rest[i] == '\t' || rest[i] == '\n')
      i++;
    if (!rest[i])
      break;
    while (rest[i] && (q || (rest[i] != ' ' && rest[i] != '\t' && rest[i] != '\n')) &&
           k < 1023) {
      char c = rest[i];
      tok[n][k++] = c;
      i++;
      if (c == '\\' && q && rest[i] && k < 1023) {
        tok[n][k++] = rest[i];
        i++;
        continue;
      }
      if (c == '"')
        q = !q;
    }
    tok[n][k] = 0;
    n++;
  }
  return n;
}

static SzList *driver_tokens_cons(SzList *tail, const char *t) {
  SzString *s = sz_string_from_cstr(t);
  SzList *out = sz_list_cons(s, tail);
  sz_release(s);
  sz_release(tail);
  return out;
}

/* Closure drivers take the same tokens as the fn-pointer path, as strings. */
static SzIo *driver_closure_io(SzDriver *d, const char *rest) {
  SzList *args = sz_list_nil();
  SzIo *io;
  if (d->nargs == 1)
    args = driver_tokens_cons(args, rest);
  else if (d->nargs > 1) {
    char tok[4][1024];
    int ntok = sz_driver_split_rest(rest, tok, 4);
    int j;
    for (j = d->nargs - 1; j >= 0; j--)
      args = driver_tokens_cons(args, j < ntok ? tok[j] : "");
  }
  io = ((SzIo * (*)(void *, void *)) d->fn)(args, d->env);
  sz_release(args);
  return io;
}

void sz_driver_run_line(const char *spec) {
  char name[64];
  const char *rest;
  SzDriver *d;
  SzIo *io;
  SzIoResult r;
  int i = 0;
  if (!spec)
    spec = "";
  while (spec[i] && spec[i] != ' ' && i < 63) {
    name[i] = spec[i];
    i++;
  }
  name[i] = 0;
  rest = spec[i] == ' ' ? spec + i + 1 : "";
  sz_sched_set_pick_name(name);
  d = sz_driver_find(name);
  if (!d) {
    fprintf(stderr, "scuzz: unknown driver %s\n", name);
    sz_panic("Ui.run: unknown driver");
  }
  if (d->closure)
    io = driver_closure_io(d, rest);
  else if (d->nargs <= 0)
    io = ((SzIo * (*)(void)) d->fn)();
  else if (d->nargs == 1) {
    if (d->kind == 1)
      io = ((SzIo * (*)(SzString *)) d->fn)(sz_drive_str(rest));
    else if (d->kind == 2)
      io = ((SzIo * (*)(int64_t)) d->fn)(
          (rest[0] && (strcmp(rest, "true") == 0 || strcmp(rest, "1") == 0))
              ? 1
              : 0);
    else
      io = ((SzIo * (*)(int64_t)) d->fn)(sz_drive_parse_int(rest));
  } else {
    char tok[4][1024];
    int ntok = sz_driver_split_rest(rest, tok, 4);
    SzList *args = sz_list_nil();
    int j;
    for (j = d->nargs - 1; j >= 0; j--) {
      const char *t = j < ntok ? tok[j] : "";
      int64_t k = sz_driver_kind_at(d->kind, j);
      void *head;
      if (k == 1)
        head = sz_drive_str(t);
      else if (k == 2)
        head = sz_box_i64((t[0] && (strcmp(t, "true") == 0 || strcmp(t, "1") == 0))
                              ? 1
                              : 0);
      else
        head = sz_box_i64(sz_drive_parse_int(t));
      {
        SzList *old = args;
        args = sz_list_cons(head, old);
        sz_release(head);
        sz_release(old);
      }
    }
    io = ((SzIo * (*)(SzList *)) d->fn)(args);
  }
  r = sz_io_unsafe_run(io);
  if (!r.ok) {
    sz_property_reject_error(r.error);
    fprintf(stderr, "scuzz: driver %s failed: %s\n", name,
            r.error ? sz_string_cstr(r.error->message) : "unknown");
    sz_panic("Ui.run: driver failed");
  }
  /* Driver work runs between pumps. Baseline the next idle frame. */
  sz_timeline_set_drive(spec);
  sz_testrt_ui_idle_reset();
  sz_property_session_step();
}

/* --- inject schema v=1 drive events --------------------------------------- */
/* Borrowed value at `key`, or NULL. The document outlives the borrow. */
SzAdt *sz_jev_key(SzAdt *obj, const char *key) {
  SzString *k;
  SzList *got;
  SzAdt *out = NULL;
  if (!obj || !sz_json_is_obj(obj))
    return NULL;
  k = sz_string_from_cstr(key);
  got = sz_json_get(obj, k);
  if (got && !sz_list_is_empty(got))
    out = (SzAdt *)sz_list_head(got);
  if (got)
    sz_release(got);
  sz_release(k);
  return out;
}

int sz_jev_has(SzAdt *obj, const char *key) {
  return sz_jev_key(obj, key) != NULL;
}

int64_t sz_jev_int(SzAdt *obj, const char *key, int64_t d) {
  SzAdt *v = sz_jev_key(obj, key);
  if (!v)
    return d;
  if (sz_json_is_int(v))
    return sz_json_int_or(v, d);
  if (sz_json_is_float(v))
    return (int64_t)sz_json_float_or(v, (double)d);
  return d;
}

double sz_jev_num(SzAdt *obj, const char *key, double d) {
  SzAdt *v = sz_jev_key(obj, key);
  if (!v)
    return d;
  if (sz_json_is_int(v))
    return (double)sz_json_int_or(v, (int64_t)d);
  if (sz_json_is_float(v))
    return sz_json_float_or(v, d);
  return d;
}

/* Borrowed cstr at `key` ("" when absent or not a string). */
const char *sz_jev_str(SzAdt *obj, const char *key) {
  SzAdt *v = sz_jev_key(obj, key);
  if (!v || !sz_json_is_str(v))
    return "";
  return sz_string_cstr((SzString *)sz_adt_payload(v));
}

int sz_jev_bool(SzAdt *obj, const char *key) {
  SzAdt *v = sz_jev_key(obj, key);
  return v ? (int)sz_json_bool_or(v, 0) : 0;
}

/* `{"op":"drive","name":n,"args":[...]}` -> the driver line. Typed args
 * become the same tokens the driver line uses. */
void sz_script_drive_json(SzAdt *ev) {
  char *buf = NULL;
  /* Drop distances from earlier drives. The climb reads the last drive. */
  fuzz_dist_clear();
  size_t len = 0, cap = 0;
  SzAdt *args;
  SzList *xs, *p;
  sz_dump_append(&buf, &len, &cap, sz_jev_str(ev, "name"));
  args = sz_jev_key(ev, "args");
  if (args && sz_json_is_arr(args)) {
    xs = sz_json_arr(args);
    for (p = xs; p && !sz_list_is_empty(p); p = sz_list_tail(p)) {
      SzAdt *a = (SzAdt *)sz_list_head(p);
      char tmp[64];
      sz_dump_append(&buf, &len, &cap, " ");
      if (a && sz_json_is_int(a)) {
        snprintf(tmp, sizeof tmp, "%lld", (long long)sz_json_int_or(a, 0));
        sz_dump_append(&buf, &len, &cap, tmp);
      } else if (a && sz_json_is_float(a)) {
        snprintf(tmp, sizeof tmp, "%g", sz_json_float_or(a, 0.0));
        sz_dump_append(&buf, &len, &cap, tmp);
      } else if (a && sz_json_is_bool(a))
        sz_dump_append(&buf, &len, &cap,
                       sz_json_bool_or(a, 0) ? "true" : "false");
      else if (a && sz_json_is_str(a))
        sz_dump_append(&buf, &len, &cap,
                       sz_string_cstr((SzString *)sz_adt_payload(a)));
    }
    sz_release(xs);
  }
  if (buf) {
    sz_driver_run_line(buf);
    sz_free(buf);
  }
}

/* IO-only drive script: every event of the document must be a drive op. */
void sz_script_run_drive_doc(const char *text) {
  SzString *doc;
  SzAdt *parsed, *json, *events;
  SzList *xs, *p;
  if (!text)
    return;
  doc = sz_string_from_cstr(text);
  parsed = sz_json_parse(doc);
  sz_release(doc);
  if (!parsed || sz_adt_tag(parsed) != 1)
    sz_panic("drive script JSON parse failed");
  json = (SzAdt *)sz_adt_payload(parsed);
  if (!sz_json_is_obj(json) || sz_jev_int(json, "v", 0) != 1 ||
      strcmp(sz_jev_str(json, "kind"), "inject") != 0 ||
      !sz_jev_has(json, "events")) {
    sz_release(parsed);
    sz_panic("drive script wants {\"v\":1,\"kind\":\"inject\",\"events\":[...]}");
  }
  events = sz_jev_key(json, "events");
  if (!sz_json_is_arr(events)) {
    sz_release(parsed);
    sz_panic("drive script events must be an array");
  }
  xs = sz_json_arr(events);
  for (p = xs; p && !sz_list_is_empty(p); p = sz_list_tail(p)) {
    SzAdt *ev = (SzAdt *)sz_list_head(p);
    if (!ev || !sz_json_is_obj(ev) ||
        strcmp(sz_jev_str(ev, "op"), "drive") != 0)
      sz_panic("drive script event must be a drive op");
    sz_script_drive_json(ev);
  }
  sz_release(xs);
  sz_release(parsed);
}

void sz_driver_run_script(const char *path) {
  FILE *f;
  char *doc = NULL;
  size_t cap = 0, len = 0;
  int c;
  if (!path || !path[0])
    return;
  f = fopen(path, "r");
  if (!f)
    return;
  while ((c = fgetc(f)) != EOF) {
    char t[2];
    t[0] = (char)c;
    t[1] = '\0';
    sz_dump_append(&doc, &len, &cap, t);
  }
  fclose(f);
  if (doc) {
    sz_script_run_drive_doc(doc);
    sz_free(doc);
  }
}
