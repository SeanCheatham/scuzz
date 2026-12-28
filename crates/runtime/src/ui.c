#define _POSIX_C_SOURCE 200809L
#include "scuzz_ui.h"

#include "scuzz_embedder.h"
#include "scuzz_mobile.h"
#include "sk_capi.h"
#ifdef __EMSCRIPTEN__
#include "web.h"
#endif

#include "rt_util.h"
#include "ui_script.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
#include <dlfcn.h>
#include <unistd.h>
#include <stdint.h>
#include <time.h>
#include <limits.h>
#include <math.h>

static int want_gpu_presenter(void) {
  const char *e = getenv("SCUZZ_SKIA");
  return e && strcmp(e, "gpu") == 0;
}

static SkSurface *make_session_surface(int pw, int ph) {
  SkSurface *s;
  if (!want_gpu_presenter())
    return sk_surface_make_raster_n32_premul(pw, ph);
  s = sk_surface_make_gpu_n32_premul(pw, ph);
  if (!s) {
#if defined(__APPLE__)
    fprintf(stderr, "missing OpenGL - install Xcode, then retry\n");
#else
    fprintf(stderr,
            "missing OpenGL - install mesa (libegl1-mesa-dev libgles2-mesa-dev "
            "libgl1-mesa-dri)\n");
#endif
  }
  return s;
}

/* Weak stubs - strong defs from embedder-desktop override when linked. */
__attribute__((weak)) int sz_embedder_available(void) { return 0; }
__attribute__((weak)) double sz_embedder_display_scale(void) { return 1.0; }
__attribute__((weak)) int sz_embedder_alive(void) { return 0; }
__attribute__((weak)) int sz_embedder_reduced_motion(void) { return 0; }
__attribute__((weak)) int sz_embedder_accessibility_available(void) {
  return 0;
}
__attribute__((weak)) void
sz_embedder_publish_accessibility(SzA11ySnapshot *snapshot, int width,
                                  int height) {
  (void)width;
  (void)height;
  sz_a11y_snapshot_free(snapshot);
}
__attribute__((weak)) int sz_embedder_present(const char *title, int point_w,
                                              int point_h, int pixel_w,
                                              int pixel_h, const uint8_t *rgba,
                                              size_t nbytes) {
  (void)title;
  (void)point_w;
  (void)point_h;
  (void)pixel_w;
  (void)pixel_h;
  (void)rgba;
  (void)nbytes;
  return 0;
}
__attribute__((weak)) void sz_embedder_shutdown(void) {}
__attribute__((weak)) int sz_embedder_poll_event(SzInputEvent *out) {
  (void)out;
  return 0;
}
__attribute__((weak)) int sz_embedder_clipboard_set(const char *text) {
  (void)text;
  return 0;
}
__attribute__((weak)) char *sz_embedder_clipboard_get(void) { return NULL; }

/* Weak stubs - strong defs from embedder-mobile override when linked. */
__attribute__((weak)) int sz_mobile_available(void) { return 0; }
__attribute__((weak)) int sz_mobile_present(const char *title, int point_w,
                                            int point_h, int pixel_w,
                                            int pixel_h, const uint8_t *rgba,
                                            size_t nbytes) {
  (void)title;
  (void)point_w;
  (void)point_h;
  (void)pixel_w;
  (void)pixel_h;
  (void)rgba;
  (void)nbytes;
  return 0;
}
__attribute__((weak)) void sz_mobile_shutdown(void) {}
__attribute__((weak)) void sz_mobile_set_keyboard(int visible) {
  (void)visible;
}
__attribute__((weak)) int sz_mobile_poll_event(SzInputEvent *out) {
  (void)out;
  return 0;
}
__attribute__((weak)) int sz_mobile_alive(void) { return 0; }
__attribute__((weak)) int sz_mobile_reduced_motion(void) { return 0; }
__attribute__((weak)) int sz_mobile_accessibility_available(void) { return 0; }
__attribute__((weak)) void sz_mobile_publish_accessibility(SzA11ySnapshot *snapshot,
                                                           int width, int height) {
  (void)width;
  (void)height;
  sz_a11y_snapshot_free(snapshot);
}
__attribute__((weak)) int sz_mobile_clipboard_set(const char *text) {
  (void)text;
  return 0;
}
__attribute__((weak)) char *sz_mobile_clipboard_get(void) { return NULL; }

/* Implemented in view.c */
int sz_view_paint(SzView *root, SkCanvas *canvas, int width, int height,
                  const SzTheme *theme);
int sz_view_motion_pending(const SzView *root);
int sz_view_layout_fresh(float width, float height);
void sz_view_layout_invalidate(void);
void sz_view_scroll_layout_ready(void);
void sz_view_scroll_layout_clear(void);
static int defer_debug_dump(const SzUiSession *session);
int sz_view_handle_tap(SzView *root, float x, float y);
int sz_view_handle_text(SzView *root, const char *text);
int sz_view_handle_text_edit(SzView *root, const char *text, int backspace);
int sz_view_handle_key(SzView *root, const char *key, const char *text,
                       int mods);
int sz_view_handle_compose(SzView *root, const char *text);

typedef enum {
  BRIDGE_INT = 1
} BridgeKind;

typedef struct BridgeItem {
  BridgeKind kind;
  SzSignalInt *sig_int;
  int64_t int_value;
  struct BridgeItem *next;
} BridgeItem;

typedef struct ReloadCode {
  void *handle;
  struct ReloadCode *next;
} ReloadCode;

struct SzUiSession {
  int64_t input_time, input_origin, input_origin_time;
  int input_origin_ready;

  SzUiConfig cfg;
  SzView *root;
  SkSurface *surface;
  SkCanvas *canvas;
  int dirty;
  int owns_view;
  const SzTheme *theme;
  BridgeItem *bridge_head;
  BridgeItem *bridge_tail;
  pthread_mutex_t bridge_lock; /* IO threads post while the pump flushes */
  SzLifecyclePhase lifecycle;
  int keyboard_visible;
  int pointer_down;
  int pointer_button;
  float pointer_x;
  float pointer_y;
  float pointer_down_x;
  float pointer_down_y;
  SzView *pointer_scroll;
  SzView *pointer_slider;
  SzView *pointer_field;
  uintptr_t pointer_scroll_id, pointer_slider_id, pointer_field_id, pointer_scope_id, pointer_option_id;
  SzUiRebuildFn rebuild;
  void *rebuild_env;
  char *watch_path;
  char *watch_fp;
  char *debug_dump_path;
  char *inject_path;
  char *inject_fp;
  int inject_playing;
  /* Script tail: hide a live dump until the four steps and the settled pump end. */
  int settle_motion;
  int record_depth, record_pumps, record_script_motion;
  size_t record_pumps_start;
  char *record_path;
  /* JSON record: event objects so far; the file rewrites on each event. */
  char *record_events;
  size_t record_events_len;
  size_t record_events_cap;
  int last_hit_seen;
  /* 1 on the pump that took the input. Later pumps do not repeat the timeline hit. */
  int last_hit_fresh;
  float last_hit_x;
  float last_hit_y;
  char *last_hit_desc;
  int hover_seen;
  float hover_x;
  float hover_y;
  char *hover_desc;
  char *record_hover_desc;
  int last_secondary_seen;
  float last_secondary_x;
  float last_secondary_y;
  char *last_secondary_desc;
  char *clipboard;
  char *title_owned;
  char *capture_schema;
  ReloadCode *code;
  int code_gen;
  unsigned pumps;
  unsigned paints;
  uint64_t signal_revision;
};

static SzUiSession *g_live_session;
static char *g_pending_title;

static void host_free(char **p);
static void record_json_event(SzUiSession *session, char *obj);
static void session_drop_pointer(SzUiSession *session);

static void session_wake_live(void) {
#ifdef __EMSCRIPTEN__
  sz_web_idle_wake();
#endif
}

static void session_mark_dirty(SzUiSession *session) {
  if (!session)
    return;
  session->dirty = 1;
  session_wake_live();
}

static int runtime_kind_ok(SzUiRuntimeKind kind) {
  return kind == SZ_UI_RUNTIME_HEADLESS || kind == SZ_UI_RUNTIME_DESKTOP ||
         kind == SZ_UI_RUNTIME_MOBILE || kind == SZ_UI_RUNTIME_WEB;
}

static void sync_keyboard(SzUiSession *session) {
  int want;
  if (!session || !session->root)
    return;
  want = sz_view_has_focused_text_field(session->root) ? 1 : 0;
  if (want == session->keyboard_visible)
    return;
  session->keyboard_visible = want;
  if (session->cfg.kind == SZ_UI_RUNTIME_MOBILE)
    sz_mobile_set_keyboard(want);
}

SzUiSession *sz_ui_mount(const SzUiConfig *cfg, SzView *root) {
  SzUiSession *s;
  int w, h, pw, ph;
  if (!cfg || !root)
    return NULL;
  if (cfg->width <= 0 || cfg->height <= 0)
    return NULL;
  if (!runtime_kind_ok(cfg->kind))
    return NULL;

  w = cfg->width;
  h = cfg->height;
  s = (SzUiSession *)sz_alloc_zero(sizeof(SzUiSession));
  s->cfg = *cfg;
  if (s->cfg.scale <= 0.0)
    s->cfg.scale = 1.0;
  /* Desktop: prefer OS backing scale so Retina text stays sharp. */
  if (s->cfg.kind == SZ_UI_RUNTIME_DESKTOP && sz_embedder_available()) {
    s->cfg.reduced_motion |= sz_embedder_reduced_motion();
    double ds = sz_embedder_display_scale();
    if (ds > s->cfg.scale)
      s->cfg.scale = ds;
  }
  if (s->cfg.kind == SZ_UI_RUNTIME_MOBILE && sz_mobile_available())
    s->cfg.reduced_motion |= sz_mobile_reduced_motion();
  s->root = root;
  sz_view_reduce_motion(root, s->cfg.reduced_motion);
  s->owns_view = 0;
  s->theme = sz_theme_default();
  s->lifecycle = SZ_LIFECYCLE_RESUME;
  pw = (int)(w * s->cfg.scale + 0.5);
  ph = (int)(h * s->cfg.scale + 0.5);
  if (pw < 1)
    pw = 1;
  if (ph < 1)
    ph = 1;
  s->surface = make_session_surface(pw, ph);
  if (!s->surface) {
    sz_free(s);
    return NULL;
  }
  s->canvas = sk_surface_get_canvas(s->surface);
  session_mark_dirty(s);
  pthread_mutex_init(&s->bridge_lock, NULL);
  {
    const char *t = cfg->title;
    if (!t || !t[0])
      t = g_pending_title;
    if (!t || !t[0])
      t = "Scuzz Lang";
    s->title_owned = sz_strdup(t);
    s->cfg.title = s->title_owned;
  }
  g_live_session = s;
  if (cfg->kind == SZ_UI_RUNTIME_DESKTOP) {
    if (sz_embedder_available()) {
      fprintf(stderr,
              "scuzz: UiRuntime.Desktop mounted (desktop embedder, scale=%.2f)\n",
              s->cfg.scale);
    } else {
      fprintf(stderr,
              "scuzz: UiRuntime.Desktop mounted (offscreen; no desktop embedder)\n");
    }
  } else if (cfg->kind == SZ_UI_RUNTIME_MOBILE) {
    if (sz_mobile_available()) {
      fprintf(stderr, "scuzz: UiRuntime.Mobile mounted (mobile embedder)\n");
    } else {
      fprintf(stderr,
              "scuzz: UiRuntime.Mobile mounted (offscreen; no mobile shell)\n");
    }
  }
  return s;
}

void sz_ui_session_take_root(SzUiSession *session) {
  if (session)
    session->owns_view = 1;
}

int sz_ui_session_replace_root(SzUiSession *session, SzView *root) {
  if (!session || !root)
    return 0;
  session_drop_pointer(session);
  if (session->owns_view)
    sz_view_free(session->root);
  session->root = root;
  sz_view_layout_invalidate();
  sz_view_reduce_motion(root, session->cfg.reduced_motion);
  sz_view_pause_motion(root, session->lifecycle != SZ_LIFECYCLE_RESUME);
  session_mark_dirty(session);
  session->keyboard_visible = 0;
  return 1;
}

/* Whole-file read for inject playback (prefix-extend). Grows like signal dump. */
static char *read_file_all(const char *path) {
  FILE *f;
  char *buf = NULL;
  size_t len = 0, cap = 0;
  char tmp[4096];
  size_t n;
  if (!path)
    return sz_strdup("");
  f = fopen(path, "rb");
  if (!f)
    return sz_strdup("");
  while ((n = fread(tmp, 1, sizeof tmp, f)) > 0) {
    if (len + n + 1 > cap) {
      size_t ncap = cap ? cap : 256;
      char *nb;
      while (len + n + 1 > ncap)
        ncap *= 2;
      nb = (char *)sz_alloc(ncap);
      if (buf) {
        memcpy(nb, buf, len);
        sz_free(buf);
      }
      buf = nb;
      cap = ncap;
    }
    memcpy(buf + len, tmp, n);
    len += n;
  }
  fclose(f);
  if (!buf)
    return sz_strdup("");
  buf[len] = '\0';
  return buf;
}

/* Small watch stamp: length plus FNV-1a of the whole file. */
static char *watch_stamp(const char *path) {
  FILE *f;
  unsigned char tmp[4096];
  size_t n, total = 0;
  uint32_t h = 2166136261u;
  char out[64];
  if (!path)
    return sz_strdup("0:0");
  f = fopen(path, "rb");
  if (!f)
    return sz_strdup("0:0");
  while ((n = fread(tmp, 1, sizeof tmp, f)) > 0) {
    size_t i;
    total += n;
    for (i = 0; i < n; i++) {
      h ^= tmp[i];
      h *= 16777619u;
    }
  }
  fclose(f);
  snprintf(out, sizeof out, "%zu:%08x", total, h);
  return sz_strdup(out);
}

static int stamp_changed(SzUiSession *session) {
  char *now;
  int changed;
  if (!session || !session->watch_path)
    return 0;
  now = watch_stamp(session->watch_path);
  changed = !session->watch_fp || strcmp(session->watch_fp, now) != 0;
  if (changed) {
    sz_free(session->watch_fp);
    session->watch_fp = now;
  } else {
    sz_free(now);
  }
  return changed;
}

void sz_ui_session_set_rebuild(SzUiSession *session, SzUiRebuildFn fn,
                               void *env, const char *schema) {
  if (!session)
    return;
  sz_free(session->capture_schema);
  session->capture_schema = schema ? sz_strdup(schema) : NULL;
  session->rebuild = fn;
  sz_release(session->rebuild_env);
  sz_retain(env);
  session->rebuild_env = env;
}

int sz_ui_session_watch(SzUiSession *session, const char *path) {
  if (!session || !path || !path[0])
    return 0;
  sz_free(session->watch_path);
  sz_free(session->watch_fp);
  session->watch_path = sz_strdup(path);
  session->watch_fp = watch_stamp(path);
  return 1;
}

int sz_ui_session_set_debug_dump(SzUiSession *session, const char *path) {
  char panic_path[1024];
  if (!session || !path || !path[0])
    return 0;
  sz_free(session->debug_dump_path);
  session->debug_dump_path = sz_strdup(path);
  snprintf(panic_path, sizeof panic_path, "%s.panic", path);
  sz_alloc_set_panic_dump(panic_path);
  sz_alloc_mark();
  return 1;
}

int sz_ui_session_set_inject(SzUiSession *session, const char *path) {
  if (!session || !path || !path[0])
    return 0;
  sz_free(session->inject_path);
  sz_free(session->inject_fp);
  session->inject_path = sz_strdup(path);
  session->inject_fp = read_file_all(path);
  return 1;
}

int sz_ui_session_set_record(SzUiSession *session, const char *path) {
  FILE *f;
  if (!session || !path || !path[0])
    return 0;
  sz_free(session->record_path);
  session->record_path = sz_strdup(path);
  sz_free(session->record_events);
  session->record_events = NULL;
  session->record_events_len = 0;
  session->record_events_cap = 0;
  session->record_pumps = 0;
  session->record_pumps_start = 0;
  /* Truncate so each process is one session. */
  f = fopen(path, "w");
  if (!f)
    return 0;
  fclose(f);
  record_json_event(session, sz_strdup(session->cfg.reduced_motion
      ? "{\"op\":\"reduceMotion\",\"value\":true}"
      : "{\"op\":\"reduceMotion\",\"value\":false}"));
  return 1;
}

static const char *runtime_kind_name(SzUiRuntimeKind kind) {
  switch (kind) {
  case SZ_UI_RUNTIME_HEADLESS:
    return "headless";
  case SZ_UI_RUNTIME_DESKTOP:
    return "desktop";
  case SZ_UI_RUNTIME_MOBILE:
    return "mobile";
  case SZ_UI_RUNTIME_WEB:
    return "web";
  default:
    return "unknown";
  }
}

static const char *lifecycle_name(SzLifecyclePhase phase) {
  switch (phase) {
  case SZ_LIFECYCLE_RESUME:
    return "resume";
  case SZ_LIFECYCLE_PAUSE:
    return "pause";
  case SZ_LIFECYCLE_STOP:
    return "stop";
  default:
    return "unknown";
  }
}

/* --- typed session schema v=2 (JSON dump) --------------------------------- */

static void fputs_json_str(FILE *f, const char *s) {
  fputc('"', f);
  sz_json_fputs_escaped(f, s);
  fputc('"', f);
}

static void fputs_views_json(FILE *f, const char *views) {
  const char *p = views;
  int first = 1;
  fputc('[', f);
  while (p && *p) {
    const char *nl = strchr(p, '\n');
    if (!first)
      fputc(',', f);
    first = 0;
    fputc('"', f);
    if (nl) {
      const char *q;
      for (q = p; q < nl; q++) {
        unsigned char c = (unsigned char)*q;
        if (c == '\\')
          fputs("\\\\", f);
        else if (c == '"')
          fputs("\\\"", f);
        else if (c == '\r')
          fputs("\\r", f);
        else if (c == '\t')
          fputs("\\t", f);
        else if (c < 0x20)
          fprintf(f, "\\u%04x", c);
        else
          fputc(*q, f);
      }
    } else {
      sz_json_fputs_escaped(f, p);
    }
    fputc('"', f);
    if (!nl)
      break;
    p = nl + 1;
  }
  fputc(']', f);
}

static void fputs_heap_json(FILE *f) {
  size_t live_bytes = 0, live_count = 0;
  int64_t db = 0, dc = 0;
  int i;
  sz_alloc_stats(&live_bytes, &live_count);
  sz_alloc_delta(&db, &dc);
  fprintf(f,
          "\"heap\":{\"live_bytes\":%zu,\"live_count\":%zu,\"peak_bytes\":%zu,"
          "\"delta_bytes\":%lld,\"delta_count\":%lld,\"kinds\":[",
          live_bytes, live_count, sz_alloc_peak_bytes(), (long long)db,
          (long long)dc);
  for (i = 0; i < SZ_RC_KIND_COUNT; i++) {
    size_t bytes = 0, count = 0;
    sz_alloc_kind_stats((uint32_t)i, &bytes, &count);
    fprintf(f, "%s{\"kind\":\"%s\",\"count\":%zu,\"bytes\":%zu}",
            i ? "," : "", sz_alloc_kind_name((uint32_t)i), count, bytes);
  }
  fputs("]}", f);
  sz_alloc_mark();
}

typedef struct SzLiveJsonCtx {
  FILE *f;
  int rows;
} SzLiveJsonCtx;

static void live_json_row(void *ptr, uint32_t kind, size_t bytes, uint32_t rc,
                          void *vctx) {
  SzLiveJsonCtx *ctx = (SzLiveJsonCtx *)vctx;
  (void)ptr;
  if (ctx->rows >= 32)
    return;
  fprintf(ctx->f, "%s{\"kind\":\"%s\",\"rc\":%u,\"bytes\":%zu}",
          ctx->rows ? "," : "", sz_alloc_kind_name(kind), (unsigned)rc,
          bytes);
  ctx->rows++;
}

static void fputs_hit_json(FILE *f, const char *key, float x, float y,
                           const char *desc) {
  fprintf(f, "\"%s\":{\"x\":%.1f,\"y\":%.1f,\"desc\":", key, (double)x,
          (double)y);
  fputs_json_str(f, desc ? desc : "NULL");
  fputc('}', f);
}

static FILE *open_atomic_file(const char *path, char **out_tmp) {
  const char suffix[] = ".scuzz-ui-XXXXXX";
  const char *slash;
  size_t dir_len;
  char *tmp;
  int fd;
  FILE *f;
  *out_tmp = NULL;
  if (!path || !path[0])
    return NULL;
  slash = strrchr(path, '/');
  dir_len = slash ? (size_t)(slash - path) + 1 : 0;
  tmp = (char *)malloc(dir_len + sizeof(suffix));
  if (!tmp)
    return NULL;
  memcpy(tmp, path, dir_len);
  memcpy(tmp + dir_len, suffix, sizeof(suffix));
  fd = mkstemp(tmp);
  if (fd < 0) {
    free(tmp);
    return NULL;
  }
  f = fdopen(fd, "wb");
  if (!f) {
    close(fd);
    remove(tmp);
    free(tmp);
    return NULL;
  }
  *out_tmp = tmp;
  return f;
}

static int close_atomic_file(FILE *f, char *tmp, const char *path) {
  int failed = ferror(f) != 0;
  if (fclose(f) != 0)
    failed = 1;
  if (failed || rename(tmp, path) != 0) {
    remove(tmp);
    free(tmp);
    return 0;
  }
  free(tmp);
  return 1;
}

int sz_ui_session_write_dump(SzUiSession *session, const char *path) {
  FILE *f;
  char *tmp;
  int ok;
  SzString *views;
  SzView *buttons[64];
  SzView *fields[64];
  SzView *scrolls[64];
  SzView *field_target;
  int n_buttons, n_fields, n_scrolls, i;
  f = open_atomic_file(path, &tmp);
  if (!f)
    return 0;
  fputs("{\"v\":2,\"kind\":\"dump\",\"signals\":", f);
  sz_signal_dump_json(f);
  fputs(",\"views\":", f);
  views = (session && session->root) ? sz_view_a11y_dump(session->root)
                                     : sz_string_from_cstr("");
  fputs_views_json(f, sz_string_cstr(views));
  fputs(",\"a11y\":", f);
  sz_view_a11y_dump_json(session ? session->root : NULL, f);
  fputs(",\"taps\":[", f);
  n_buttons = sz_ui_collect_buttons(session, buttons, 64);
  for (i = 0; i < n_buttons; i++) {
    SzRect fr = sz_view_control_frame(buttons[i]);
    fprintf(f, "%s{\"i\":%d,\"label\":", i ? "," : "", i);
    fputs_json_str(f, sz_view_a11y_label(buttons[i]));
    fprintf(f, ",\"x\":%.17g,\"y\":%.17g,\"w\":%.17g,\"h\":%.17g}", (double)fr.x,
            (double)fr.y, (double)fr.w, (double)fr.h);
  }
  fputs("],\"fields\":[", f);
  n_fields = (session && session->root)
                 ? sz_view_collect_text_fields(session->root, fields, 64)
                 : 0;
  field_target = (session && session->root) ? sz_view_edit_target(session->root)
                                            : NULL;
  for (i = 0; i < n_fields; i++) {
    int secret = sz_view_text_field_is_secret(fields[i]);
    const char *pre = sz_view_text_field_preedit(fields[i]);
    fprintf(f, "%s{\"i\":%d,\"target\":%s,\"label\":", i ? "," : "", i,
            fields[i] == field_target ? "true" : "false");
    fputs_json_str(f, sz_view_a11y_label(fields[i]));
    fputs(",\"value\":", f);
    fputs_json_str(f, secret ? "" : sz_view_text_field_value(fields[i]));
    fprintf(f, ",\"caret\":%d,\"sel_start\":%d,\"sel_end\":%d,\"preedit\":",
            sz_view_text_field_caret(fields[i]),
            sz_view_text_field_sel_start(fields[i]),
            sz_view_text_field_sel_end(fields[i]));
    fputs_json_str(f, !secret && pre ? pre : "");
    fputc('}', f);
  }
  fputs("],\"editors\":[", f);
  {
    SzView *editors[64];
    SzView *ed_target;
    int n_editors = (session && session->root)
                        ? sz_view_collect_editors(session->root, editors, 64)
                        : 0;
    ed_target = sz_view_edit_target(session->root);
    for (i = 0; i < n_editors; i++) {
      const char *pre = sz_view_editor_preedit(editors[i]);
      int d, nd = sz_view_editor_diag_count(editors[i]);
      fprintf(f,
              "%s{\"i\":%d,\"target\":%s,\"caret\":%d,\"sel_start\":%d,"
              "\"sel_end\":%d,\"scroll_x\":%.0f,\"scroll_y\":%.0f,\"lines\":%d,"
              "\"diags\":[",
              i ? "," : "", i, editors[i] == ed_target ? "true" : "false",
              sz_view_editor_caret(editors[i]),
              sz_view_editor_sel_start(editors[i]),
              sz_view_editor_sel_end(editors[i]),
              (double)sz_view_editor_scroll_x(editors[i]),
              (double)sz_view_editor_scroll_y(editors[i]),
              sz_view_editor_line_count(editors[i]));
      for (d = 0; d < nd; d++)
        fprintf(f, "%s{\"line\":%d,\"severity\":%d}", d ? "," : "",
                sz_view_editor_diag_line(editors[i], d),
                sz_view_editor_diag_severity(editors[i], d));
      fprintf(f, "],\"tokens\":%d,\"inlays\":%d,\"folds\":%d,\"preedit\":",
              sz_view_editor_token_count(editors[i]),
              sz_view_editor_inlay_count(editors[i]),
              sz_view_editor_fold_count(editors[i]));
      fputs_json_str(f, pre ? pre : "");
      fputs(",\"value\":", f);
      fputs_json_str(f, sz_view_editor_value(editors[i]));
      fputc('}', f);
    }
  }
  fputs("],\"splits\":[", f);
  {
    SzView *splits[64];
    int n_splits = (session && session->root)
                       ? sz_view_collect_splits(session->root, splits, 64)
                       : 0;
    for (i = 0; i < n_splits; i++)
      fprintf(f, "%s{\"i\":%d,\"frac\":%d}", i ? "," : "", i,
              sz_view_split_frac(splits[i]));
  }
  fputs("],\"overlays\":[", f);
  {
    SzView *overlays[64];
    SzView *top = NULL;
    int n_ov = (session && session->root)
                   ? sz_view_collect_overlays(session->root, overlays, 64)
                   : 0;
    int j;
    for (j = n_ov - 1; j >= 0; j--) {
      if (sz_view_overlay_is_open(overlays[j])) {
        top = overlays[j];
        break;
      }
    }
    for (i = 0; i < n_ov; i++)
      fprintf(f, "%s{\"i\":%d,\"top\":%s,\"open\":%s}", i ? "," : "", i,
              overlays[i] == top ? "true" : "false",
              sz_view_overlay_is_open(overlays[i]) ? "true" : "false");
  }
  fputs("],\"selects\":", f);
  sz_view_selects_dump_json(session ? session->root : NULL, f);
  fputs(",\"transitions\":", f);
  sz_view_transitions_dump_json(session ? session->root : NULL, f);
  fprintf(f, ",\"reducedMotion\":%s", session && session->cfg.reduced_motion ? "true" : "false");
  fputs(",\"scrolls\":[", f);
  n_scrolls = sz_ui_collect_scrolls(session, scrolls, 64);
  for (i = 0; i < n_scrolls; i++) {
    fprintf(f, "%s{\"i\":%d,\"label\":", i ? "," : "", i);
    fputs_json_str(f, sz_view_a11y_label(scrolls[i]));
    fputc('}', f);
  }
  fputc(']', f);
  if (session && session->last_hit_seen) {
    fputc(',', f);
    fputs_hit_json(f, "last_hit", session->last_hit_x, session->last_hit_y,
                   session->last_hit_desc);
  }
  if (session && session->hover_seen) {
    fputc(',', f);
    fputs_hit_json(f, "hover", session->hover_x, session->hover_y,
                   session->hover_desc);
  }
  if (session && session->last_secondary_seen) {
    fputc(',', f);
    fputs_hit_json(f, "last_secondary", session->last_secondary_x,
                   session->last_secondary_y, session->last_secondary_desc);
  }
  if (session && session->debug_dump_path && path &&
      strcmp(path, session->debug_dump_path) == 0) {
    SzLiveJsonCtx ctx;
    fprintf(f,
            ",\"session\":{\"runtime\":\"%s\",\"width\":%d,\"height\":%d,"
            "\"title\":",
            runtime_kind_name(session->cfg.kind), session->cfg.width,
            session->cfg.height);
    fputs_json_str(f, sz_ui_session_title(session));
    fputs(",\"focus\":", f);
    fputs_json_str(f, session->root ? sz_view_focus_kind(session->root)
                                    : "none");
    fprintf(f, ",\"lifecycle\":\"%s\",\"keyboard\":%s,\"pumps\":%u}",
            lifecycle_name(session->lifecycle),
            session->keyboard_visible ? "true" : "false", session->pumps);
    fputc(',', f);
    fputs_heap_json(f);
    fputs(",\"live\":[", f);
    ctx.f = f;
    ctx.rows = 0;
    sz_alloc_walk(live_json_row, &ctx);
    fputc(']', f);
  }
  fputs("}\n", f);
  ok = close_atomic_file(f, tmp, path);
  sz_string_free(views);
  return ok;
}

int sz_ui_session_dump_now(SzUiSession *session) {
  if (!session || !session->debug_dump_path)
    return 0;
  return sz_ui_session_write_dump(session, session->debug_dump_path);
}

int sz_ui_session_reload(SzUiSession *session) {
  SzView *root;
  int ok;
  if (!session || !session->rebuild)
    return 0;
  root = session->rebuild(session->rebuild_env);
  if (!root)
    return 0;
  if (root == session->root) {
    session_mark_dirty(session);
    ok = 1;
  } else
    ok = sz_ui_session_replace_root(session, root);
  return ok;
}

static int copy_file(const char *src, const char *dst) {
  FILE *in, *out;
  char buf[4096];
  size_t n;
  in = fopen(src, "rb");
  if (!in)
    return 0;
  out = fopen(dst, "wb");
  if (!out) {
    fclose(in);
    return 0;
  }
  while ((n = fread(buf, 1, sizeof buf, in)) > 0) {
    if (fwrite(buf, 1, n, out) != n) {
      fclose(in);
      fclose(out);
      return 0;
    }
  }
  fclose(in);
  fclose(out);
  return 1;
}

static void close_reload_code(void *handle) {
  sz_string_lit_cache_clear();
  dlclose(handle);
}

int sz_ui_session_load_code(SzUiSession *session, const char *path) {
  char staged[1024];
  void *h;
  SzUiRebuildFn fn;
  if (!session || !path || !path[0])
    return 0;
  session->code_gen++;
  if (snprintf(staged, sizeof staged, "%s.load-%d", path, session->code_gen) >=
      (int)sizeof staged)
    return 0;
  if (!copy_file(path, staged)) {
    unlink(staged);
    return 0;
  }
  h = dlopen(staged, RTLD_NOW | RTLD_LOCAL);
  if (!h) {
    unlink(staged);
    return 0;
  }
  fn = (SzUiRebuildFn)dlsym(h, "sz_ui_reload_rebuild");
  if (!fn) {
    close_reload_code(h);
    unlink(staged);
    return 0;
  }
  unlink(staged);
  const char *schema = (const char *)dlsym(h, "sz_ui_reload_capture");
  if (!schema || !session->capture_schema || strcmp(schema, session->capture_schema)) {
    fprintf(stderr, "scuzz: reload changes captured bindings or type layouts. Restart the app.\n");
    close_reload_code(h);
    return 0;
  }
  /* IO callbacks can retain code from an earlier View. Keep it until unmount. */
  ReloadCode *code = (ReloadCode *)sz_alloc(sizeof *code);
  code->handle = h;
  code->next = session->code;
  session->code = code;
  session->rebuild = fn;
  return 1;
}

void sz_ui_bridge_post_int(SzUiSession *session, SzSignalInt *sig, int64_t value) {
  BridgeItem *it;
  if (!session || !sig)
    return;
  pthread_mutex_lock(&session->bridge_lock);
  /* A pump observes the last value in each adjacent write group. */
  if (session->bridge_tail && session->bridge_tail->kind == BRIDGE_INT &&
      session->bridge_tail->sig_int == sig) {
    session->bridge_tail->int_value = value;
    session_mark_dirty(session);
    pthread_mutex_unlock(&session->bridge_lock);
    return;
  }
  /* Host malloc: IO threads post while the UI thread pumps, and the
   * tracked heap is single-threaded. */
  it = (BridgeItem *)malloc(sizeof(BridgeItem));
  if (!it)
    sz_panic("ui: out of memory");
  it->kind = BRIDGE_INT;
  it->next = NULL;
  it->sig_int = sig;
  it->int_value = value;
  if (session->bridge_tail)
    session->bridge_tail->next = it;
  else
    session->bridge_head = it;
  session->bridge_tail = it;
  session_mark_dirty(session);
  pthread_mutex_unlock(&session->bridge_lock);
}

static void sz_ui_bridge_flush(SzUiSession *session) {
  BridgeItem *it, *next;
  if (!session)
    return;
  pthread_mutex_lock(&session->bridge_lock);
  it = session->bridge_head;
  session->bridge_head = NULL;
  session->bridge_tail = NULL;
  pthread_mutex_unlock(&session->bridge_lock);
  while (it) {
    next = it->next;
    if (it->kind == BRIDGE_INT)
      sz_signal_int_set(it->sig_int, it->int_value);
    free(it);
    it = next;
  }
}

/* Hit/hover strings are host malloc so a tap does not count as heap growth. */
static char *host_dup(const char *s) {
  size_t n;
  char *out;
  if (!s)
    s = "";
  n = strlen(s);
  out = (char *)malloc(n + 1);
  if (!out)
    sz_panic("ui: out of memory");
  memcpy(out, s, n + 1);
  return out;
}

static void host_free(char **p) {
  if (!p)
    return;
  free(*p);
  *p = NULL;
}

static void session_drop_pointer(SzUiSession *session) {
  if (!session)
    return;
  session->pointer_down = 0;
  sz_view_set_pressed_at(session->root, 0.f, 0.f, 0);
  session->pointer_button = 0;
  session->pointer_scroll = NULL;
  session->pointer_slider = NULL;
  session->pointer_field = NULL;
  session->hover_seen = 0;
  host_free(&session->hover_desc);
  session->last_hit_seen = 0;
  session->last_hit_fresh = 0;
  host_free(&session->last_hit_desc);
  session->last_secondary_seen = 0;
  host_free(&session->last_secondary_desc);
  host_free(&session->record_hover_desc);
  if (session->root)
    sz_view_clear_hover(session->root);
}

void sz_ui_unmount(SzUiSession *session) {
  if (!session)
    return;
  if (g_live_session == session)
    g_live_session = NULL;
  session_drop_pointer(session);
  sz_ui_bridge_flush(session);
  pthread_mutex_destroy(&session->bridge_lock);
  if (session->cfg.kind == SZ_UI_RUNTIME_DESKTOP)
    sz_embedder_shutdown();
  if (session->cfg.kind == SZ_UI_RUNTIME_MOBILE) {
    sz_mobile_set_keyboard(0);
    sz_mobile_shutdown();
  }
  if (session->surface)
    sk_surface_unref(session->surface);
  if (session->owns_view)
    sz_view_free(session->root);
  sz_release(session->rebuild_env);
  session->rebuild_env = NULL;
  while (session->code) {
    ReloadCode *code = session->code;
    session->code = code->next;
    close_reload_code(code->handle);
    sz_free(code);
  }
  sz_free(session->capture_schema);
  sz_free(session->watch_path);
  sz_free(session->watch_fp);
  sz_free(session->debug_dump_path);
  session->debug_dump_path = NULL;
  sz_alloc_set_panic_dump(NULL);
  sz_free(session->inject_path);
  sz_free(session->inject_fp);
  sz_free(session->record_path);
  sz_free(session->record_events);
  host_free(&session->last_hit_desc);
  host_free(&session->hover_desc);
  host_free(&session->record_hover_desc);
  host_free(&session->last_secondary_desc);
  sz_free(session->clipboard);
  sz_free(session->title_owned);
  sz_free(session);
}

static void format_last_hit_desc(SzView *hit, char *buf, size_t cap) {
  sz_view_format_hit_id(hit, buf, cap);
}

static void session_note_hit(SzUiSession *session, float x, float y,
                              const char *desc, int fired) {
  if (!session)
    return;
  session->last_hit_seen = 1;
  session->last_hit_fresh = 1;
  session->last_hit_x = x;
  session->last_hit_y = y;
  host_free(&session->last_hit_desc);
  session->last_hit_desc = host_dup(desc);
  if (fired)
    sz_property_note_hit(desc);
}

static void session_set_last_hit(SzUiSession *session, float x, float y,
                                 SzView *hit_if_fired) {
  if (!session) return;
  char desc[256];
  format_last_hit_desc(hit_if_fired, desc, sizeof desc);
  session_note_hit(session, x, y, desc, hit_if_fired != NULL);
}

static void session_set_hover(SzUiSession *session, float x, float y,
                              SzView *tip) {
  char desc[256];
  if (!session)
    return;
  format_last_hit_desc(tip, desc, sizeof desc);
  session->hover_seen = 1;
  session->hover_x = x;
  session->hover_y = y;
  host_free(&session->hover_desc);
  session->hover_desc = host_dup(desc);
}

static void session_clear_hover(SzUiSession *session) {
  if (!session)
    return;
  session->hover_seen = 0;
  host_free(&session->hover_desc);
  if (session->root)
    sz_view_clear_hover(session->root);
}

static void session_set_last_secondary(SzUiSession *session, float x, float y,
                                       SzView *hit_if_fired) {
  char desc[256];
  if (!session)
    return;
  format_last_hit_desc(hit_if_fired, desc, sizeof desc);
  session->last_secondary_seen = 1;
  session->last_secondary_x = x;
  session->last_secondary_y = y;
  host_free(&session->last_secondary_desc);
  session->last_secondary_desc = host_dup(desc);
}

static int find_tap_index_at(SzUiSession *session, float x, float y) {
  SzView *buttons[64];
  SzView *hit;
  int n, i;
  if (!session || !session->root)
    return -1;
  sz_view_layout(session->root, (float)session->cfg.width,
                 (float)session->cfg.height, session->theme);
  hit = sz_view_hit_test(session->root, x, y);
  if (!hit || !sz_view_is_tap_target(hit))
    return -1;
  if (sz_view_kind(hit) == SZ_VIEW_SLIDER)
    return -1;
  n = sz_ui_collect_buttons(session, buttons, 64);
  for (i = 0; i < n; i++) {
    if (buttons[i] == hit)
      return i;
  }
  return -1;
}

static int event_pointer_button(const SzInputEvent *ev) {
  if (ev && ev->pointer_button == 3)
    return 3;
  return 1;
}

/* --- typed session schema v=1 (JSON record) ------------------------------- */
/* A record writes the inject schema. Each live OS event appends one object
 * to `record_events` and rewrites the whole document. */

static int clipboard_chord(const char *key, int mods);

/* JSON string body escaping: same dialect as the JSON dump writer. */
static void json_append_escaped(char **buf, size_t *len, size_t *cap,
                                const char *s) {
  const char *p;
  if (!s)
    return;
  for (p = s; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (c == '\\')
      sz_dump_append(buf, len, cap, "\\\\");
    else if (c == '"')
      sz_dump_append(buf, len, cap, "\\\"");
    else if (c == '\n')
      sz_dump_append(buf, len, cap, "\\n");
    else if (c == '\r')
      sz_dump_append(buf, len, cap, "\\r");
    else if (c == '\t')
      sz_dump_append(buf, len, cap, "\\t");
    else if (c < 0x20) {
      char tmp[8];
      snprintf(tmp, sizeof tmp, "\\u%04x", c);
      sz_dump_append(buf, len, cap, tmp);
    } else {
      char t[2];
      t[0] = (char)c;
      t[1] = '\0';
      sz_dump_append(buf, len, cap, t);
    }
  }
}

/* Append one event object and rewrite the record file. */
static void record_json_event(SzUiSession *session, char *obj) {
  FILE *f;
  char *tmp;
  if (!obj) return;
  if (!session || !session->record_path || session->record_depth || session->inject_playing) {
    sz_free(obj); return;
  }
  session->record_pumps = 0;
  if (session->record_events_len > 0)
    sz_dump_append(&session->record_events, &session->record_events_len,
                   &session->record_events_cap, ",");
  sz_dump_append(&session->record_events, &session->record_events_len,
                 &session->record_events_cap, obj);
  sz_free(obj);
  f = open_atomic_file(session->record_path, &tmp);
  if (!f)
    return;
  fputs("{\"v\":1,\"kind\":\"inject\",\"manualPumps\":true,\"events\":[", f);
  fputs(session->record_events, f);
  fputs("]}\n", f);
  (void)close_atomic_file(f, tmp, session->record_path);
}

void sz_ui_session_script_begin(SzUiSession *session) {
  if (session) session->record_depth++;
}

void sz_ui_session_script_end(SzUiSession *session) {
  if (session && session->record_depth > 0) session->record_depth--;
}

static void record_painted_pump(SzUiSession *session) {
  if (!session || !session->record_path || session->record_depth || session->inject_playing || session->record_script_motion) return;
  int count = 1;
  size_t start = session->record_events_len;
  if (session->record_pumps > 0 && session->record_pumps < INT_MAX) {
    count = session->record_pumps + 1;
    start = session->record_pumps_start;
    session->record_events_len = start;
    session->record_events[start] = 0;
  }
  char event[64];
  snprintf(event, sizeof event, "{\"op\":\"pump\",\"k\":%d}", count);
  record_json_event(session, sz_strdup(event));
  session->record_pumps = count;
  session->record_pumps_start = start;
}

/* `{"op":"<op>","i":N}` on a tap-target hit. A miss records a point:
 * `tap` degrades to `xy`, `secondary` keeps its name (same as the text). */
static char *jrec_tap_or_xy(SzUiSession *session, const char *op, float x,
                            float y) {
  char *buf = NULL;
  size_t len = 0, cap = 0;
  char tmp[128];
  int idx = find_tap_index_at(session, x, y);
  if (idx >= 0)
    snprintf(tmp, sizeof tmp, "{\"op\":\"%s\",\"i\":%d}", op, idx);
  else
    snprintf(tmp, sizeof tmp, "{\"op\":\"%s\",\"x\":%.1f,\"y\":%.1f}",
             strcmp(op, "tap") == 0 ? "xy" : op, (double)x, (double)y);
  sz_dump_append(&buf, &len, &cap, tmp);
  return buf;
}

static void jrec_mod(char **buf, size_t *len, size_t *cap, int *first,
                     const char *name) {
  sz_dump_append(buf, len, cap, *first ? "\"" : ",\"");
  sz_dump_append(buf, len, cap, name);
  sz_dump_append(buf, len, cap, "\"");
  *first = 0;
}

static char *jrec_key(const SzInputEvent *ev) {
  char *buf = NULL;
  size_t len = 0, cap = 0;
  sz_dump_append(&buf, &len, &cap, "{\"op\":\"key\",\"key\":\"");
  json_append_escaped(&buf, &len, &cap, ev->key);
  sz_dump_append(&buf, &len, &cap, "\"");
  if (ev->text && ev->text[0]) {
    sz_dump_append(&buf, &len, &cap, ",\"text\":\"");
    json_append_escaped(&buf, &len, &cap, ev->text);
    sz_dump_append(&buf, &len, &cap, "\"");
  }
  if (ev->key_mods) {
    int first = 1;
    sz_dump_append(&buf, &len, &cap, ",\"mods\":[");
    if (ev->key_mods & SZ_KEY_SHIFT)
      jrec_mod(&buf, &len, &cap, &first, "shift");
    if (ev->key_mods & SZ_KEY_CTRL)
      jrec_mod(&buf, &len, &cap, &first, "ctrl");
    if (ev->key_mods & SZ_KEY_CMD)
      jrec_mod(&buf, &len, &cap, &first, "cmd");
    if (ev->key_mods & SZ_KEY_ALT)
      jrec_mod(&buf, &len, &cap, &first, "alt");
    sz_dump_append(&buf, &len, &cap, "]");
  }
  if (ev->key_repeat)
    sz_dump_append(&buf, &len, &cap, ",\"repeat\":true");
  sz_dump_append(&buf, &len, &cap, "}");
  return buf;
}

static char *jrec_str_event(const char *op, const char *key,
                            const char *value) {
  char *buf = NULL;
  size_t len = 0, cap = 0;
  sz_dump_append(&buf, &len, &cap, "{\"op\":\"");
  sz_dump_append(&buf, &len, &cap, op);
  sz_dump_append(&buf, &len, &cap, "\"");
  if (key) {
    sz_dump_append(&buf, &len, &cap, ",\"");
    sz_dump_append(&buf, &len, &cap, key);
    sz_dump_append(&buf, &len, &cap, "\":\"");
    json_append_escaped(&buf, &len, &cap, value);
    sz_dump_append(&buf, &len, &cap, "\"");
  }
  sz_dump_append(&buf, &len, &cap, "}");
  return buf;
}

static char *jrec_accessibility(SzUiSession *session, const SzInputEvent *event) {
  const char *action = sz_ui_a11y_action_name(event->a11y_action);
  if (!action[0]) return NULL;
  SzA11ySnapshot *snapshot = sz_ui_session_a11y_snapshot(session);
  int64_t index = -1;
  for (size_t i = 0; i < sz_a11y_snapshot_count(snapshot); i++) {
    if (sz_a11y_snapshot_node(snapshot, i)->id == event->a11y_id) {
      index = (int64_t)i;
      break;
    }
  }
  sz_a11y_snapshot_free(snapshot);
  char *buffer = NULL, number[160];
  size_t length = 0, capacity = 0;
  snprintf(number, sizeof number, "{\"op\":\"accessibility\",\"i\":%lld,\"action\":\"%s\"",
    (long long)index, action);
  sz_dump_append(&buffer, &length, &capacity, number);
  if (event->a11y_action == SZ_A11Y_SET_TEXT) {
    sz_dump_append(&buffer, &length, &capacity, ",\"text\":\"");
    json_append_escaped(&buffer, &length, &capacity, event->text);
    sz_dump_append(&buffer, &length, &capacity, "\"");
  } else if (event->a11y_action == SZ_A11Y_SET_SELECTION) {
    snprintf(number, sizeof number, ",\"start\":%d,\"end\":%d", event->a11y_start, event->a11y_end);
    sz_dump_append(&buffer, &length, &capacity, number);
  } else if (event->a11y_action == SZ_A11Y_SET_VALUE) {
    snprintf(number, sizeof number, ",\"value\":%lld", (long long)event->a11y_value);
    sz_dump_append(&buffer, &length, &capacity, number);
  }
  sz_dump_append(&buffer, &length, &capacity, "}");
  return buffer;
}

/* JSON sibling of record_live_event. Same branch conditions, object out. */
static void record_live_event_json(SzUiSession *session,
                                   const SzInputEvent *ev) {
  if (ev->kind == SZ_INPUT_ACCESSIBILITY) {
    record_json_event(session, jrec_accessibility(session, ev));
  } else if (ev->kind == SZ_INPUT_TAP) {
    record_json_event(session, jrec_tap_or_xy(session, "tap", ev->x, ev->y));
  } else if (ev->kind == SZ_INPUT_RESIZE) {
    char *buf = NULL;
    size_t len = 0, cap = 0;
    char tmp[160];
    snprintf(tmp, sizeof tmp,
             "{\"op\":\"resize\",\"width\":%d,\"height\":%d,\"scale\":%.6g}",
             ev->width, ev->height, ev->scale);
    sz_dump_append(&buf, &len, &cap, tmp);
    record_json_event(session, buf);
  } else if (ev->kind == SZ_INPUT_LIFECYCLE) {
    record_json_event(session,
                      jrec_str_event("lifecycle", "phase",
                                     lifecycle_name(ev->lifecycle)));
  } else if (ev->kind == SZ_INPUT_REDUCED_MOTION) {
    record_json_event(session, sz_strdup(ev->reduced_motion ? "{\"op\":\"reduceMotion\",\"value\":true}" : "{\"op\":\"reduceMotion\",\"value\":false}"));
  } else if (ev->kind == SZ_INPUT_KEYBOARD) {
    char *buf = NULL;
    size_t len = 0, cap = 0;
    sz_dump_append(&buf, &len, &cap,
                   ev->keyboard_visible ? "{\"op\":\"keyboard\",\"visible\":true}"
                                        : "{\"op\":\"keyboard\",\"visible\":false}");
    record_json_event(session, buf);
  } else if (ev->kind == SZ_INPUT_KEY && ev->key && ev->key[0]) {
    if (!clipboard_chord(ev->key, ev->key_mods))
      record_json_event(session, jrec_key(ev));
  } else if (ev->kind == SZ_INPUT_COMPOSE) {
    if (ev->text && ev->text[0])
      record_json_event(session, jrec_str_event("compose", "value", ev->text));
    else
      record_json_event(session, jrec_str_event("commit", NULL, NULL));
  } else if (ev->kind == SZ_INPUT_TEXT_EDIT) {
    if (!ev->text || !ev->text[0])
      record_json_event(session, jrec_str_event("backspace", NULL, NULL));
    else
      record_json_event(session, jrec_str_event("type", "value", ev->text));
  } else if (ev->kind == SZ_INPUT_POINTER &&
             ev->pointer_phase == SZ_POINTER_MOVE && !session->pointer_down) {
    SzView *tip;
    char desc[256];
    if (session->root) {
      sz_view_layout(session->root, (float)session->cfg.width,
                     (float)session->cfg.height, session->theme);
      tip = sz_view_tooltip_at(session->root, ev->x, ev->y);
    } else
      tip = NULL;
    format_last_hit_desc(tip, desc, sizeof desc);
    if (!session->record_hover_desc ||
        strcmp(session->record_hover_desc, desc) != 0) {
      char *buf = NULL;
      size_t len = 0, cap = 0;
      char tmp[128];
      snprintf(tmp, sizeof tmp, "{\"op\":\"hover\",\"x\":%.1f,\"y\":%.1f}",
               (double)ev->x, (double)ev->y);
      sz_dump_append(&buf, &len, &cap, tmp);
      record_json_event(session, buf);
      host_free(&session->record_hover_desc);
      session->record_hover_desc = host_dup(desc);
    }
  } else if (ev->kind == SZ_INPUT_POINTER &&
             ev->pointer_phase == SZ_POINTER_UP && session->pointer_down) {
    float dx = ev->x - session->pointer_down_x;
    float dy = ev->y - session->pointer_down_y;
    if (session->pointer_button == 3 || ev->pointer_button == 3) {
      if (dx * dx + dy * dy <= 64.f)
        record_json_event(session,
                          jrec_tap_or_xy(session, "secondary", ev->x, ev->y));
    } else if (session->pointer_field && dx * dx + dy * dy > 64.f) {
      char *buf = NULL;
      size_t len = 0, cap = 0;
      char tmp[160];
      snprintf(tmp, sizeof tmp,
               "{\"op\":\"drag\",\"x1\":%.1f,\"y1\":%.1f,\"x2\":%.1f,\"y2\":%.1f}",
               (double)session->pointer_down_x, (double)session->pointer_down_y,
               (double)ev->x, (double)ev->y);
      sz_dump_append(&buf, &len, &cap, tmp);
      record_json_event(session, buf);
    } else if (session->pointer_slider) {
      char *buf = NULL;
      size_t len = 0, cap = 0;
      char tmp[128];
      snprintf(tmp, sizeof tmp, "{\"op\":\"xy\",\"x\":%.1f,\"y\":%.1f}",
               (double)ev->x, (double)ev->y);
      sz_dump_append(&buf, &len, &cap, tmp);
      record_json_event(session, buf);
    } else if (dx * dx + dy * dy <= 64.f)
      record_json_event(session, jrec_tap_or_xy(session, "tap", ev->x, ev->y));
  } else if (ev->kind == SZ_INPUT_SCROLL && session->root) {
    SzView *scrolls[64];
    SzView *hit;
    int n, i, idx;
    sz_view_layout(session->root, (float)session->cfg.width,
                   (float)session->cfg.height, session->theme);
    hit = sz_view_scroll_wheel_target(session->root, ev->x, ev->y, ev->dx,
                                      ev->dy);
    if (hit) {
      n = sz_ui_collect_scrolls(session, scrolls, 64);
      idx = -1;
      for (i = 0; i < n; i++) {
        if (scrolls[i] == hit) {
          idx = i;
          break;
        }
      }
      if (idx >= 0) {
        char *buf = NULL;
        size_t len = 0, cap = 0;
        char tmp[160];
        if (ev->dx != 0.f)
          snprintf(tmp, sizeof tmp,
                   "{\"op\":\"scroll\",\"i\":%d,\"dx\":%.0f,\"dy\":%.0f}", idx,
                   (double)ev->dx, (double)ev->dy);
        else
          snprintf(tmp, sizeof tmp, "{\"op\":\"scroll\",\"i\":%d,\"dy\":%.0f}",
                   idx, (double)ev->dy);
        sz_dump_append(&buf, &len, &cap, tmp);
        record_json_event(session, buf);
      }
    }
  }
}

/* JSON sibling of record_clipboard_verb. */
static void record_clipboard_verb_json(SzUiSession *session, int op) {
  if (op == 1)
    record_json_event(session, jrec_str_event("copy", NULL, NULL));
  else if (op == 2)
    record_json_event(session, jrec_str_event("cut", NULL, NULL));
  else if (session->clipboard && session->clipboard[0])
    record_json_event(session,
                      jrec_str_event("paste", "value", session->clipboard));
  else
    record_json_event(session, jrec_str_event("paste", NULL, NULL));
}

static void session_set_clipboard(SzUiSession *session, const char *text) {
  if (!session)
    return;
  sz_free(session->clipboard);
  session->clipboard = sz_strdup(text ? text : "");
}

static void clipboard_os_set(SzUiSession *session, const char *text) {
  if (!session)
    return;
  if (session->cfg.kind == SZ_UI_RUNTIME_DESKTOP && sz_embedder_available())
    (void)sz_embedder_clipboard_set(text ? text : "");
  if (session->cfg.kind == SZ_UI_RUNTIME_MOBILE && sz_mobile_available())
    (void)sz_mobile_clipboard_set(text ? text : "");
}

static void clipboard_os_pull(SzUiSession *session) {
  char *os = NULL;
  if (!session)
    return;
  if (session->cfg.kind == SZ_UI_RUNTIME_DESKTOP && sz_embedder_available())
    os = sz_embedder_clipboard_get();
  if (!os && session->cfg.kind == SZ_UI_RUNTIME_MOBILE && sz_mobile_available())
    os = sz_mobile_clipboard_get();
  if (os) {
    session_set_clipboard(session, os);
    free(os);
  }
}

static char *field_sel_dup(SzView *field) {
  const char *s;
  int a, b, n;
  char *out;
  if (!field)
    return sz_strdup("");
  if (sz_view_kind(field) == SZ_VIEW_EDITOR) {
    s = sz_view_editor_value(field);
    a = sz_view_editor_sel_start(field);
    b = sz_view_editor_sel_end(field);
  } else {
    s = sz_view_text_field_value(field);
    a = sz_view_text_field_sel_start(field);
    b = sz_view_text_field_sel_end(field);
  }
  if (!s)
    s = "";
  n = (int)strlen(s);
  if (a < 0)
    a = 0;
  if (b > n)
    b = n;
  if (b < a)
    b = a;
  out = (char *)sz_alloc((size_t)(b - a) + 1);
  memcpy(out, s + a, (size_t)(b - a));
  out[b - a] = '\0';
  return out;
}

/* 0 none, 1 copy, 2 cut, 3 paste. Ctrl/Cmd + c/x/v. */
static int clipboard_chord(const char *key, int mods) {
  unsigned char c;
  if (!key || !key[0] || key[1] != '\0')
    return 0;
  if ((mods & (SZ_KEY_CTRL | SZ_KEY_CMD)) == 0)
    return 0;
  c = (unsigned char)key[0];
  if (c >= 'A' && c <= 'Z')
    c = (unsigned char)(c - 'A' + 'a');
  if (c == 'c')
    return 1;
  if (c == 'x')
    return 2;
  if (c == 'v')
    return 3;
  return 0;
}

/* 0 none; else a toolbar a11y label. Ctrl/Cmd + s/f/k/p; Ctrl/Cmd+Shift+f/p. */
static const char *app_chord_label(const char *key, int mods) {
  unsigned char c;
  if (!key || !key[0] || key[1] != '\0')
    return NULL;
  if ((mods & (SZ_KEY_CTRL | SZ_KEY_CMD)) == 0)
    return NULL;
  c = (unsigned char)key[0];
  if (c >= 'A' && c <= 'Z')
    c = (unsigned char)(c - 'A' + 'a');
  if (c == 's')
    return "Save";
  if (c == 'f')
    return (mods & SZ_KEY_SHIFT) ? "Format" : "Find";
  if (c == 'k')
    return "Hover";
  if (c == 'p')
    return (mods & SZ_KEY_SHIFT) ? "Palette" : "Complete";
  if (c == 'd')
    return "Def";
  return NULL;
}

static void record_clipboard_verb(SzUiSession *session, int op) {
  if (!session || !session->record_path || op < 1 || op > 3)
    return;
  record_clipboard_verb_json(session, op);
}

/* Append one OS event to the record file. Script / inject playback must not
 * call this. */
static void record_live_event(SzUiSession *session, const SzInputEvent *ev) {
  if (!session || !session->record_path || !ev)
    return;
  record_live_event_json(session, ev);
}

/* Live OS path: record then inject. Tests call this to simulate drain. */
void sz_ui_session_input_time(SzUiSession *session, int64_t milliseconds) {
  if (!session || !session->root || milliseconds < session->input_time || milliseconds < 0)
    sz_panic("UI input time must not move backwards");
  session->input_time = milliseconds;
  sz_view_input_time(session->root, milliseconds);
}

static void record_select_input_time(SzUiSession *session, const SzInputEvent *event) {
  if (event->kind != SZ_INPUT_KEY && event->kind != SZ_INPUT_TEXT && event->kind != SZ_INPUT_TEXT_EDIT) return;
  sz_view_prepare_input(session->root);
  SzView *focused = sz_view_focused(session->root);
  if (!focused || sz_view_kind(focused) != SZ_VIEW_SELECT) return;
  int64_t now = sz_clock_monotonic_ms_sync();
  if (!session->input_origin_ready) {
    session->input_origin_ready = 1;
    session->input_origin = now;
    session->input_origin_time = session->input_time;
  }
  int64_t elapsed = now > session->input_origin ? now - session->input_origin : 0;
  int64_t time = elapsed > INT64_MAX - session->input_origin_time ? INT64_MAX : session->input_origin_time + elapsed;
  if (time < session->input_time) time = session->input_time;
  sz_ui_session_input_time(session, time);
  if (session->record_path) {
    char entry[96];
    snprintf(entry, sizeof entry, "{\"op\":\"inputTime\",\"ms\":%lld}", (long long)time);
    record_json_event(session, sz_strdup(entry));
  }
}

int sz_ui_session_live_inject(SzUiSession *session, const SzInputEvent *event) {
  int chord = 0;
  int ok;
  if (!session || !event)
    return 0;
  record_select_input_time(session, event);
  if (event->kind == SZ_INPUT_KEY)
    chord = clipboard_chord(event->key, event->key_mods);
  if (chord) {
    ok = sz_ui_inject_sync(session, event);
    record_clipboard_verb(session, chord);
    return ok;
  }
  record_live_event(session, event);
  return sz_ui_inject_sync(session, event);
}

static void inject_native_event(SzUiSession *session, SzInputEvent *event) {
  if (event->kind == SZ_INPUT_REDUCED_MOTION) {
    const char *forced = getenv("SCUZZ_UI_REDUCED_MOTION");
    if (forced && !strcmp(forced, "1"))
      event->reduced_motion = 1;
  }
  (void)sz_ui_session_live_inject(session, event);
}

static void drain_mobile_events(SzUiSession *session) {
  SzInputEvent ev;
  if (!session || session->cfg.kind != SZ_UI_RUNTIME_MOBILE)
    return;
  if (!sz_mobile_available())
    return;
  while (sz_mobile_poll_event(&ev))
    inject_native_event(session, &ev);
}

static void drain_desktop_events(SzUiSession *session) {
  SzInputEvent ev;
  int left;
  if (!session || session->cfg.kind != SZ_UI_RUNTIME_DESKTOP)
    return;
  if (!sz_embedder_available() && !sz_embedder_accessibility_available())
    return;
  /* One pump takes a bounded batch. A live event storm must not skip inject.
   * Quit has to run. */
  for (left = 32; left > 0 && sz_embedder_poll_event(&ev); left--)
    inject_native_event(session, &ev);
}

/* The inject document plays whole on change. It is not appended. */
static int take_inject(SzUiSession *session, char **out) {
  char *now;
  if (!session || !session->inject_path || !out)
    return 0;
  *out = NULL;
  now = read_file_all(session->inject_path);
  if (session->inject_fp && strcmp(session->inject_fp, now) == 0) {
    sz_free(now);
    return 0;
  }
  if (!now[0]) {
    sz_free(session->inject_fp);
    session->inject_fp = now;
    return 0;
  }
  *out = sz_strdup(now);
  sz_free(session->inject_fp);
  session->inject_fp = now;
  return 1;
}

static void copy_requests(SzUiSession *session) {
  SzView *button;
  while ((button = sz_view_take_copy(session->root))) {
    const char *text = sz_view_copy_payload(button);
    session_set_clipboard(session, text);
#ifdef __EMSCRIPTEN__
    if (session->cfg.kind == SZ_UI_RUNTIME_WEB) {
      sz_web_copy(button, text);
      continue;
    }
#endif
    int success = 1;
    if (session->cfg.kind == SZ_UI_RUNTIME_DESKTOP && sz_embedder_available())
      success = sz_embedder_clipboard_set(text);
    if (session->cfg.kind == SZ_UI_RUNTIME_MOBILE && sz_mobile_available())
      success = sz_mobile_clipboard_set(text);
    sz_view_copy_result(button, success);
    session_mark_dirty(session);
  }
}

int sz_ui_pump_sync(SzUiSession *session) {
  size_t nbytes = 0;
  const uint8_t *rgba;
  int pw, ph;
  float scale;
  SzTheme paint_theme;
  const SzTheme *theme;
  int need_dump;
  int played_inject = 0;
  if (!session)
    return 0;
  if (session->lifecycle == SZ_LIFECYCLE_STOP)
    return 0;
  /* Pull OS events before the frame (host-driven mobile / desktop shell). */
  drain_mobile_events(session);
  drain_desktop_events(session);
  /* Read dirty and the bridge under the lock: IO threads post concurrently. */
  pthread_mutex_lock(&session->bridge_lock);
  need_dump = session->dirty || session->bridge_head != NULL;
  pthread_mutex_unlock(&session->bridge_lock);
  if (stamp_changed(session)) {
    const char *code = getenv("SCUZZ_UI_RELOAD_CODE");
    if ((!code || !code[0] || sz_ui_session_load_code(session, code)) &&
        sz_ui_session_reload(session))
      need_dump = 1;
  }
  if (!session->inject_playing) {
    char *delta = NULL;
    if (take_inject(session, &delta)) {
      session->inject_playing = 1;
      session->record_script_motion = 1;
      sz_ui_script_play_json(session, delta);
      sz_free(delta);
      session->inject_playing = 0;
      played_inject = 1;
      need_dump = 1;
    }
  }
  /* Quit stops the session. The pump succeeds and does not paint. */
  if (session->lifecycle == SZ_LIFECYCLE_STOP)
    return 1;
  if (session->signal_revision != sz_signal_revision()) {
    session_mark_dirty(session);
    sz_view_layout_invalidate();
  }
  /* UI-thread hop: apply signal writes posted from completed IO. */
  sz_ui_bridge_flush(session);
  pthread_mutex_lock(&session->bridge_lock);
  need_dump = need_dump || session->dirty || session->bridge_head != NULL;
  pthread_mutex_unlock(&session->bridge_lock);
  if (need_dump) record_painted_pump(session);
  if (!need_dump) {
    int recorded = 0;
    session->pumps += 1;
    /* A clean paint still records file writes from the previous input. */
    if (sz_ui_script_pending() && sz_testrt_oracles_armed() &&
        (sz_property_session_armed() || getenv("SCUZZ_TIMELINE_DUMP")) &&
        sz_timeline_idle_needs_record()) {
      if (session->root) {
        SzString *views = sz_view_a11y_dump(session->root);
        sz_property_stash_a11y(sz_string_cstr(views));
        sz_string_free(views);
      }
      sz_property_stash_last_hit(NULL);
      sz_property_session_step();
      recorded = 1;
    }
    if (sz_testrt_oracles_armed()) {
      if (recorded || sz_io_ui_pending()) sz_testrt_ui_idle_reset();
      else {
        sz_testrt_ui_idle_check();
        sz_testrt_ui_idle_snapshot();
      }
    }
    return 1;
  }

  scale = (float)session->cfg.scale;
  if (scale < 0.01f)
    scale = 1.f;
  pw = sk_surface_width(session->surface);
  ph = sk_surface_height(session->surface);
  theme = session->theme;
  if (scale != 1.f) {
    paint_theme = *session->theme;
    paint_theme.font_px *= scale;
    paint_theme.pad *= scale;
    paint_theme.gap *= scale;
    paint_theme.control_h *= scale;
    paint_theme.px_scale = scale;
    theme = &paint_theme;
  }
  /* Paint in device pixels. Layout is restored to logical points afterward
   * so hit-testing / inject stay in the same space as embedder events. */
  if (session->hover_seen)
    sz_view_set_hover_at(session->root, session->hover_x, session->hover_y);
  else
    sz_view_clear_hover(session->root);
  /* Publish screen text before the raster. A mobile CPU frame is large.
   * The reader must see the new text while that paint is still running. */
  if (need_dump && session->debug_dump_path &&
      session->cfg.kind == SZ_UI_RUNTIME_MOBILE && !defer_debug_dump(session))
    sz_ui_session_write_dump(session, session->debug_dump_path);
  /* The dump is already visible. A mobile raster blocks this thread.
   * Return before that raster so the next tap is read while the request runs. */
  if (played_inject && session->cfg.kind == SZ_UI_RUNTIME_MOBILE) {
    if (session->root && sz_view_motion_pending(session->root))
      session_mark_dirty(session);
    session->pumps += 1;
    session->signal_revision = sz_signal_revision();
    return 1;
  }
  uintptr_t focus_before_paint = sz_view_id(sz_view_focused(session->root));
  if (!sz_view_paint(session->root, session->canvas, pw, ph, theme))
    return 0;
  if (scale != 1.f)
    sz_view_layout(session->root, (float)session->cfg.width,
                   (float)session->cfg.height, session->theme);
  if (session->lifecycle == SZ_LIFECYCLE_RESUME &&
      focus_before_paint != sz_view_id(sz_view_focused(session->root)))
    sync_keyboard(session);
  pthread_mutex_lock(&session->bridge_lock);
  /* A post during paint leaves bridge work. Keep dirty so the next pump
   * and quiesce sample that work. */
  session->dirty = session->bridge_head != NULL;
  pthread_mutex_unlock(&session->bridge_lock);
  /* Publish the desktop runtime before AppKit presents. A native window
   * can stall. The reader must see the runtime while that work runs. */
  if (need_dump && session->debug_dump_path &&
      session->cfg.kind == SZ_UI_RUNTIME_DESKTOP &&
      session->lifecycle != SZ_LIFECYCLE_STOP && !defer_debug_dump(session))
    sz_ui_session_write_dump(session, session->debug_dump_path);
  /* Desktop peer: present to OS surface when embedder is available. */
  if (session->cfg.kind == SZ_UI_RUNTIME_DESKTOP &&
      session->lifecycle == SZ_LIFECYCLE_RESUME &&
      sz_embedder_accessibility_available()) {
    sz_embedder_publish_accessibility(sz_ui_session_a11y_snapshot(session),
                                      session->cfg.width, session->cfg.height);
  }
  if (session->lifecycle != SZ_LIFECYCLE_STOP &&
      session->cfg.kind == SZ_UI_RUNTIME_DESKTOP && sz_embedder_available()) {
    rgba = sk_surface_peek_pixels(session->surface, &nbytes);
    if (rgba) {
      sz_embedder_present(session->cfg.title, session->cfg.width,
                          session->cfg.height, pw, ph, rgba, nbytes);
    }
  }
  /* Mobile peer: present when resumed and shell is available. */
  if (session->cfg.kind == SZ_UI_RUNTIME_MOBILE &&
      session->lifecycle == SZ_LIFECYCLE_RESUME && sz_mobile_available()) {
    if (sz_mobile_accessibility_available())
      sz_mobile_publish_accessibility(sz_ui_session_a11y_snapshot(session),
        session->cfg.width, session->cfg.height);
    rgba = sk_surface_peek_pixels(session->surface, &nbytes);
    if (rgba) {
      sz_mobile_present(session->cfg.title, session->cfg.width,
                        session->cfg.height, pw, ph, rgba, nbytes);
    }
  }
#ifdef __EMSCRIPTEN__
  if (session->cfg.kind == SZ_UI_RUNTIME_WEB) {
    rgba = sk_surface_peek_pixels(session->surface, &nbytes);
    if (rgba) sz_web_present(pw, ph, rgba);
  }
#endif
  session->pumps += 1;
  session->paints += 1;
  session->signal_revision = sz_signal_revision();
  /* Leak oracle: heap must not grow across consecutive idle pumps. A dirty
   * frame resets the baseline. */
  if (sz_testrt_oracles_armed()) {
    if (need_dump || sz_io_ui_pending())
      sz_testrt_ui_idle_reset();
    else {
      sz_testrt_ui_idle_check();
      sz_testrt_ui_idle_snapshot();
    }
  }
  if (need_dump && session->debug_dump_path && !defer_debug_dump(session))
    sz_ui_session_write_dump(session, session->debug_dump_path);
  if (sz_testrt_oracles_armed() &&
      (sz_property_session_armed() || getenv("SCUZZ_TIMELINE_DUMP"))) {
    if (session->root) {
      SzString *views = sz_view_a11y_dump(session->root);
      sz_property_stash_a11y(sz_string_cstr(views));
      sz_string_free(views);
    }
    /* Record the hit on this pump only. The session dump keeps it. */
    sz_property_stash_last_hit(
        (session->last_hit_seen && session->last_hit_fresh)
            ? session->last_hit_desc
            : NULL);
    sz_property_session_step();
  }
  session->last_hit_fresh = 0;
  if (!session->inject_playing && !session->record_depth &&
      !sz_view_motion_pending(session->root)) session->record_script_motion = 0;
  /* A step that this pump painted asks for the next pump. */
  if (need_dump && session->root && sz_view_motion_pending(session->root))
    session_mark_dirty(session);
  return 1;
}

/* Skip the live dump while a script still owes motion pumps. */
static int defer_debug_dump(const SzUiSession *session) {
  return session && session->settle_motion && session->root &&
         sz_view_motion_pending(session->root);
}

void sz_ui_pump_after_event(SzUiSession *session) {
  int steps;
  if (!session || !sz_ui_session_alive(session))
    return;
  /* A mobile raster frame is large. Finish a press on later pumps.
   * The live dump shows the new signal before those frames.
   * The next tap can land while a request is still in flight. */
  if (session->cfg.kind == SZ_UI_RUNTIME_MOBILE)
    return;
  /* Explicit transitions keep their next input boundary. Other motion
   * finishes in four steps and one settled pump. */
  session->settle_motion = 1;
  for (steps = 0; steps < 5; steps++) {
    if (!sz_ui_pump_sync(session))
      sz_panic("Ui.run: script pump failed");
    if (!sz_ui_session_alive(session))
      break;
    if (!session->root || sz_view_transition_pending(session->root) ||
        !sz_view_motion_pending(session->root)) break;
  }
  session->settle_motion = 0;
}

static int inject_pointer(SzUiSession *session, const SzInputEvent *event) {
  float dx, dy;
  const float tap_slop2 = 64.f; /* 8px squared */
  int button = event_pointer_button(event);

  if (!session->root)
    return 0;

  /* Make frames current for hit / scroll targeting. */
  sz_view_layout(session->root, (float)session->cfg.width,
                 (float)session->cfg.height, session->theme);

  SzView *scope = sz_view_input_scope(session->root);
  if (session->pointer_down && event->pointer_phase != SZ_POINTER_DOWN &&
      session->pointer_scope_id != sz_view_id(scope)) {
    session->pointer_scroll = session->pointer_slider = session->pointer_field = NULL;
    sz_view_set_pressed_at(session->root, 0, 0, 0);
    if (event->pointer_phase == SZ_POINTER_UP)
      session->pointer_down = 0;
    session_mark_dirty(session);
    return 1;
  }
  if (session->pointer_down) {
    session->pointer_scroll = sz_view_find(scope, session->pointer_scroll_id);
    session->pointer_slider = sz_view_find(scope, session->pointer_slider_id);
    session->pointer_field = sz_view_find(scope, session->pointer_field_id);
    if ((session->pointer_slider_id && !session->pointer_slider) ||
        (session->pointer_field_id && !session->pointer_field) ||
        (session->pointer_scroll_id && !session->pointer_scroll)) {
      session->pointer_scope_id = 0;
      sz_view_set_pressed_at(session->root, 0, 0, 0);
      if (event->pointer_phase == SZ_POINTER_UP) session->pointer_down = 0;
      session_mark_dirty(session);
      return 1;
    }
  }

  switch (event->pointer_phase) {
  case SZ_POINTER_DOWN: {
    SzView *hit = sz_view_hit_test(session->root, event->x, event->y);
    if (hit && sz_view_kind(hit) == SZ_VIEW_TOOLTIP) return 1;
    session->pointer_down = 1;
    session->pointer_scope_id = sz_view_id(scope);
    session->pointer_option_id = hit && sz_view_kind(hit) == SZ_VIEW_SELECT_OPTION ? sz_view_id(hit) : 0;
    sz_view_set_pressed_at(session->root, event->x, event->y, button == 1);
    session->pointer_button = button;
    session->pointer_x = event->x;
    session->pointer_y = event->y;
    session->pointer_down_x = event->x;
    session->pointer_down_y = event->y;
    session_clear_hover(session);
    session->pointer_field = NULL;
    if (button == 3) {
      session->pointer_slider = NULL;
      session->pointer_scroll = NULL;
    } else if (hit && sz_view_kind(hit) == SZ_VIEW_SLIDER) {
      sz_view_focus(session->root, hit);
      sync_keyboard(session);
      session->pointer_slider = hit;
      session->pointer_scroll = NULL;
      sz_view_slider_set_at(hit, event->x);
    } else if (hit && sz_view_kind(hit) == SZ_VIEW_SPLIT) {
      sz_view_focus(session->root, hit);
      sync_keyboard(session);
      session->pointer_slider = hit;
      session->pointer_scroll = NULL;
      sz_view_split_set_at(hit, event->x);
    } else if (hit && (sz_view_kind(hit) == SZ_VIEW_TEXT_FIELD ||
                      sz_view_kind(hit) == SZ_VIEW_EDITOR)) {
      session->pointer_slider = NULL;
      session->pointer_scroll = NULL;
      session->pointer_field = hit;
      int keyboard_was_requested = session->keyboard_visible;
      (void)sz_view_handle_tap(session->root, event->x, event->y);
      sync_keyboard(session);
      if (keyboard_was_requested && session->keyboard_visible &&
          session->cfg.kind == SZ_UI_RUNTIME_MOBILE)
        sz_mobile_set_keyboard(1);
    } else {
      session->pointer_slider = NULL;
      session->pointer_scroll =
          sz_view_scroll_at(session->root, event->x, event->y);
    }
    session->pointer_scroll_id = sz_view_id(session->pointer_scroll);
    session->pointer_slider_id = sz_view_id(session->pointer_slider);
    session->pointer_field_id = sz_view_id(session->pointer_field);
    session_mark_dirty(session);
    return 1;
  }
  case SZ_POINTER_MOVE:
    if (!session->pointer_down) {
      SzView *tip = sz_view_tooltip_at(session->root, event->x, event->y);
      (void)sz_view_set_hover_at(session->root, event->x, event->y);
      session_set_hover(session, event->x, event->y, tip);
      session->pointer_x = event->x;
      session->pointer_y = event->y;
      session_mark_dirty(session);
      return 1;
    }
    dx = event->x - session->pointer_down_x;
    dy = event->y - session->pointer_down_y;
    sz_view_set_pressed_at(session->root, event->x, event->y,
                          session->pointer_button == 1 &&
                          dx * dx + dy * dy <= tap_slop2 &&
                          sz_view_hit_test(session->root, event->x, event->y) ==
                          sz_view_hit_test(session->root, session->pointer_down_x,
                                           session->pointer_down_y));
    session_mark_dirty(session);
    dx = event->x - session->pointer_x;
    dy = event->y - session->pointer_y;
    if (session->pointer_button == 3) {
      session->pointer_x = event->x;
      session->pointer_y = event->y;
      return 1;
    }
    if (session->pointer_slider) {
      if (sz_view_kind(session->pointer_slider) == SZ_VIEW_SPLIT)
        sz_view_split_set_at_xy(session->pointer_slider, event->x, event->y);
      else
        sz_view_slider_set_at_xy(session->pointer_slider, event->x, event->y);
      session_mark_dirty(session);
    } else if (session->pointer_field) {
      (void)sz_view_edit_extend_to_xy(session->pointer_field, event->x,
                                      event->y);
      session_mark_dirty(session);
    } else if (session->pointer_scroll) {
      float ldx = dx, ldy = dy;
      if (!sz_view_layout_delta(session->pointer_scroll, &ldx, &ldy)) return 1;
      /* Finger movement changes the scroll offset in layout coordinates. */
      if (sz_view_scroll_is_h(session->pointer_scroll)) {
        if (ldx > 0.5f || ldx < -0.5f) {
          sz_view_scroll_by(session->pointer_scroll, -ldx);
          session_mark_dirty(session);
        }
      } else if (ldy > 0.5f || ldy < -0.5f) {
        sz_view_scroll_by(session->pointer_scroll, -ldy);
        session_mark_dirty(session);
      }
    }
    session->pointer_x = event->x;
    session->pointer_y = event->y;
    return 1;
  case SZ_POINTER_UP:
    if (!session->pointer_down)
      return 0;
    if (button != session->pointer_button)
      return 1;
    dx = event->x - session->pointer_down_x;
    dy = event->y - session->pointer_down_y;
    session->pointer_down = 0;
    sz_view_set_pressed_at(session->root, 0.f, 0.f, 0);
    session_mark_dirty(session);
    session->pointer_scroll = NULL;
    if (session->pointer_button == 3) {
      SzView *hit = NULL;
      if (dx * dx + dy * dy <= tap_slop2) {
        hit = sz_view_hit_test(session->root, event->x, event->y);
        session_set_last_secondary(session, event->x, event->y, hit);
        (void)sz_view_handle_secondary(session->root, event->x, event->y);
        session_mark_dirty(session);
      }
      session->pointer_slider = NULL;
      session->pointer_field = NULL;
      session->pointer_button = 0;
      return 1;
    }
    if (session->pointer_slider) {
      SzView *sl = session->pointer_slider;
      if (sz_view_kind(sl) == SZ_VIEW_SPLIT)
        sz_view_split_set_at(sl, event->x);
      else
        sz_view_slider_set_at(sl, event->x);
      session_set_last_hit(session, event->x, event->y, sl);
      if (sz_view_kind(sl) == SZ_VIEW_SLIDER)
        sz_view_slider_release(sl);
      session->pointer_slider = NULL;
      session->pointer_field = NULL;
      session_mark_dirty(session);
      return 1;
    }
    if (session->pointer_field) {
      if (dx * dx + dy * dy > tap_slop2)
        (void)sz_view_edit_extend_to_xy(session->pointer_field, event->x,
                                        event->y);
      else
        (void)sz_view_handle_tap(session->root, event->x, event->y);
      sync_keyboard(session);
      session->pointer_field = NULL;
      session_mark_dirty(session);
      return 1;
    }
    if (dx * dx + dy * dy <= tap_slop2) {
      SzView *hit = sz_view_hit_test(session->root, event->x, event->y);
      if (session->pointer_option_id && session->pointer_option_id != sz_view_id(hit)) return 1;
      int fired = sz_view_handle_tap(session->root, event->x, event->y);
      session_set_last_hit(session, event->x, event->y, fired ? hit : NULL);
      if (fired)
        sync_keyboard(session);
      session_mark_dirty(session);
    }
    session->pointer_field = NULL;
    return 1;
  default:
    return 0;
  }
}

int sz_ui_scroll_index_xy(SzUiSession *session, int index, float dx, float dy) {
  SzView *scrolls[64];
  int count;
  if (!session || !session->root || session->lifecycle == SZ_LIFECYCLE_STOP)
    return 0;
  sz_view_layout(session->root, (float)session->cfg.width,
                 (float)session->cfg.height, session->theme);
  count = sz_ui_collect_scrolls(session, scrolls, 64);
  if (index < 0 || index >= count)
    return 0;
  if (dx != 0.f)
    (void)sz_view_scroll_pan(scrolls[index], dx, dy);
  else
    sz_view_scroll_by(scrolls[index], dy);
  session_mark_dirty(session);
  return 1;
}

static int inject_event(SzUiSession *session, const SzInputEvent *event) {
  SzView *scroll;
  if (!session || !event || !session->root)
    return 0;
  if (session->lifecycle == SZ_LIFECYCLE_STOP &&
      event->kind != SZ_INPUT_LIFECYCLE)
    return 0;
  if (event->kind != SZ_INPUT_SCROLL)
    sz_view_scroll_layout_clear();

  switch (event->kind) {
  case SZ_INPUT_ACCESSIBILITY: {
    if (session->lifecycle != SZ_LIFECYCLE_RESUME) return 0;
    sz_view_layout(session->root, (float)session->cfg.width,
                    (float)session->cfg.height, session->theme);
    SzView *target = sz_view_find(session->root, event->a11y_id);
    SzRect bounds = sz_view_control_frame(target);
    char description[256];
    format_last_hit_desc(target, description, sizeof description);
    SzA11yRequest request = {.id = event->a11y_id,
      .action = (SzA11yAction)event->a11y_action, .text = event->text,
      .selection_start = event->a11y_start, .selection_end = event->a11y_end,
      .value = event->a11y_value};
    if (!sz_view_a11y_action(session->root, &request)) return 0;
    if (event->a11y_action == SZ_A11Y_ACTIVATE)
      session_note_hit(session, bounds.x + bounds.w / 2, bounds.y + bounds.h / 2,
                         description, 1);
    sync_keyboard(session);
    session_mark_dirty(session);
    return 1;
  }
  case SZ_INPUT_TAP: {
    SzView *hit;
    int fired;
    sz_view_layout(session->root, (float)session->cfg.width,
                   (float)session->cfg.height, session->theme);
    hit = sz_view_hit_test(session->root, event->x, event->y);
    fired = sz_view_handle_tap(session->root, event->x, event->y);
    session_set_last_hit(session, event->x, event->y, fired ? hit : NULL);
    if (fired)
      sync_keyboard(session);
    /* Miss is a successful inject; mark dirty so live dump rewrites. */
    session_mark_dirty(session);
    return 1;
  }
  case SZ_INPUT_TEXT:
    if (!sz_view_handle_text(session->root, event->text))
      return 0;
    sync_keyboard(session);
    session_mark_dirty(session);
    return 1;
  case SZ_INPUT_TEXT_EDIT: {
    int backspace = !event->text || !event->text[0];
    if (!sz_view_handle_text_edit(session->root, event->text, backspace))
      return 0;
    sync_keyboard(session);
    session_mark_dirty(session);
    return 1;
  }
  case SZ_INPUT_KEY: {
    int chord = clipboard_chord(event->key, event->key_mods);
    if (chord == 1) {
      if (!sz_ui_session_copy(session))
        return 0;
      return 1;
    }
    if (chord == 2) {
      if (!sz_ui_session_cut(session))
        return 0;
      return 1;
    }
    if (chord == 3) {
      if (!sz_ui_session_paste(session, NULL))
        return 0;
      return 1;
    }
    {
      const char *lab = app_chord_label(event->key, event->key_mods);
      if (lab) {
        sz_view_layout(session->root, (float)session->cfg.width,
                       (float)session->cfg.height, session->theme);
        (void)sz_view_tap_label(session->root, lab);
        session_mark_dirty(session);
        return 1;
      }
    }
    if (!sz_view_handle_key(session->root, event->key, event->text,
                            event->key_mods))
      return 0;
    sync_keyboard(session);
    session_mark_dirty(session);
    return 1;
  }
  case SZ_INPUT_COMPOSE:
    if (!sz_view_handle_compose(session->root, event->text))
      return 0;
    sync_keyboard(session);
    session_mark_dirty(session);
    return 1;
  case SZ_INPUT_RESIZE: {
    double scale = event->scale == 0 ? session->cfg.scale : event->scale;
    SkSurface *surface;
    if (event->width <= 0 || event->height <= 0 || !isfinite(scale) ||
        scale <= 0 || event->width * scale > INT_MAX - 0.5 ||
        event->height * scale > INT_MAX - 0.5)
      return 0;
    if (event->width == session->cfg.width &&
        event->height == session->cfg.height && scale == session->cfg.scale)
      return 1;
    {
      int pw = (int)(event->width * scale + 0.5);
      int ph = (int)(event->height * scale + 0.5);
      if (pw < 1)
        pw = 1;
      if (ph < 1)
        ph = 1;
      surface = make_session_surface(pw, ph);
    }
    if (!surface)
      return 0;
    sk_surface_unref(session->surface);
    session->surface = surface;
    session->cfg.scale = scale;
    session->cfg.width = event->width;
    session->cfg.height = event->height;
    session->canvas = sk_surface_get_canvas(session->surface);
    sz_view_layout(session->root, (float)session->cfg.width,
                   (float)session->cfg.height, session->theme);
    sz_view_reveal_focus(session->root);
    session_mark_dirty(session);
    return 1;
  }
  case SZ_INPUT_POINTER:
    return inject_pointer(session, event);
  case SZ_INPUT_SCROLL:
    if (!sz_view_layout_fresh((float)session->cfg.width,
                              (float)session->cfg.height))
      sz_view_layout(session->root, (float)session->cfg.width,
                     (float)session->cfg.height, session->theme);
    scroll = sz_view_scroll_wheel_target(session->root, event->x, event->y,
                                         event->dx, event->dy);
    if (!scroll)
      return 0;
    float ldx = event->dx, ldy = event->dy;
    if (sz_view_layout_delta(scroll, &ldx, &ldy) &&
        sz_view_scroll_pan(scroll, ldx, ldy)) {
      sz_view_layout(session->root, (float)session->cfg.width,
                     (float)session->cfg.height, session->theme);
      sz_view_scroll_layout_ready();
    }
    session_mark_dirty(session);
    return 1;
  case SZ_INPUT_LIFECYCLE:
    if (event->lifecycle != SZ_LIFECYCLE_RESUME &&
        event->lifecycle != SZ_LIFECYCLE_PAUSE &&
        event->lifecycle != SZ_LIFECYCLE_STOP)
      return 0;
    session->lifecycle = event->lifecycle;
    sz_view_pause_motion(session->root, event->lifecycle != SZ_LIFECYCLE_RESUME);
    if (event->lifecycle == SZ_LIFECYCLE_PAUSE ||
        event->lifecycle == SZ_LIFECYCLE_STOP) {
      session->keyboard_visible = 0;
      if (session->cfg.kind == SZ_UI_RUNTIME_MOBILE)
        sz_mobile_set_keyboard(0);
    }
    session_mark_dirty(session);
    return 1;
  case SZ_INPUT_REDUCED_MOTION:
    session->cfg.reduced_motion = event->reduced_motion != 0;
    sz_view_reduce_motion(session->root, session->cfg.reduced_motion);
    session_mark_dirty(session);
    return 1;
  case SZ_INPUT_KEYBOARD:
    session->keyboard_visible = event->keyboard_visible ? 1 : 0;
    if (session->cfg.kind == SZ_UI_RUNTIME_MOBILE)
      sz_mobile_set_keyboard(session->keyboard_visible);
    session_mark_dirty(session);
    return 1;
  default:
    return 0;
  }
}

int sz_ui_inject_sync(SzUiSession *session, const SzInputEvent *event) {
  if (session && session->root) sz_view_input_time(session->root, session->input_time);
  int result = inject_event(session, event);
  if (session && session->root) copy_requests(session);
  return result;
}

int sz_ui_session_activate_view(SzUiSession *session, SzView *target) {
  SzRect fr;
  float x, y;
  if (!session || !target || !session->root)
    return 0;
  uintptr_t target_id = sz_view_id(target);
  sz_view_layout(session->root, (float)session->cfg.width,
                 (float)session->cfg.height, session->theme);
  target = sz_view_find(session->root, target_id);
  if (!target) return 0;
  fr = sz_view_control_frame(target);
  x = fr.x + fr.w * 0.5f;
  y = fr.y + fr.h * 0.5f;
  SzView *scope = sz_view_input_scope(session->root);
  if (scope && sz_view_kind(scope) == SZ_VIEW_SELECT && target != scope && !sz_view_find(scope, sz_view_id(target)))
    target = scope;
  if (!sz_view_activate(session->root, target, x, y))
    return 0;
  copy_requests(session);
  session_set_last_hit(session, x, y, target);
  sync_keyboard(session);
  session_mark_dirty(session);
  return 1;
}

int sz_ui_session_set_caret(SzUiSession *session, int index, int offset) {
  SzView *target;
  if (!session || !session->root)
    return 0;
  if (index >= 0) {
    if (!sz_view_focus_text_field_at(session->root, index))
      return 0;
    target = sz_view_text_field_target(session->root);
    if (!sz_view_set_text_field_caret(target, offset))
      return 0;
  } else {
    if (!sz_view_focus_edit_target(session->root))
      return 0;
    target = sz_view_edit_target(session->root);
    if (sz_view_kind(target) == SZ_VIEW_EDITOR) {
      if (!sz_view_set_editor_caret(target, offset))
        return 0;
    } else if (!sz_view_set_text_field_caret(target, offset))
      return 0;
  }
  session_mark_dirty(session);
  return 1;
}

int sz_ui_session_set_sel(SzUiSession *session, int index, int start, int end) {
  SzView *target;
  if (!session || !session->root)
    return 0;
  if (index >= 0) {
    if (!sz_view_focus_text_field_at(session->root, index))
      return 0;
    target = sz_view_text_field_target(session->root);
    if (!sz_view_set_text_field_sel(target, start, end))
      return 0;
  } else {
    if (!sz_view_focus_edit_target(session->root))
      return 0;
    target = sz_view_edit_target(session->root);
    if (sz_view_kind(target) == SZ_VIEW_EDITOR) {
      if (!sz_view_set_editor_sel(target, start, end))
        return 0;
    } else if (!sz_view_set_text_field_sel(target, start, end))
      return 0;
  }
  session_mark_dirty(session);
  return 1;
}

int sz_ui_session_copy(SzUiSession *session) {
  SzView *target;
  char *sel;
  if (!session || !session->root)
    return 0;
  target = sz_view_edit_target(session->root);
  if (!target)
    return 0;
  sel = field_sel_dup(target);
  if (sel[0]) {
    session_set_clipboard(session, sel);
    clipboard_os_set(session, sel);
  }
  sz_free(sel);
  session_mark_dirty(session);
  return 1;
}

int sz_ui_session_cut(SzUiSession *session) {
  SzView *target;
  SzInputEvent ev;
  int a, b;
  if (!sz_ui_session_copy(session))
    return 0;
  target = sz_view_edit_target(session->root);
  if (!target)
    return 1;
  if (sz_view_kind(target) == SZ_VIEW_EDITOR) {
    a = sz_view_editor_sel_start(target);
    b = sz_view_editor_sel_end(target);
  } else {
    a = sz_view_text_field_sel_start(target);
    b = sz_view_text_field_sel_end(target);
  }
  if (b <= a)
    return 1;
  memset(&ev, 0, sizeof ev);
  ev.kind = SZ_INPUT_KEY;
  ev.key = "Backspace";
  if (!sz_view_handle_key(session->root, ev.key, "", 0))
    return 0;
  sync_keyboard(session);
  session_mark_dirty(session);
  return 1;
}

int sz_ui_session_paste(SzUiSession *session, const char *text) {
  SzView *target;
  const char *payload;
  if (!session || !session->root)
    return 0;
  target = sz_view_edit_target(session->root);
  if (!target)
    return 0;
  if (text && text[0]) {
    session_set_clipboard(session, text);
    clipboard_os_set(session, text);
  } else
    clipboard_os_pull(session);
  payload = session->clipboard ? session->clipboard : "";
  if (!payload[0]) {
    session_mark_dirty(session);
    return 1;
  }
  if (!sz_view_handle_text_edit(session->root, payload, 0))
    return 0;
  sync_keyboard(session);
  session_mark_dirty(session);
  return 1;
}

int sz_ui_snapshot_png_bytes(SzUiSession *session, uint8_t **out, size_t *out_len) {
  if (!session || !out || !out_len)
    return 0;
  /* Use the last completed frame after Stop. */
  if (session->dirty && session->lifecycle != SZ_LIFECYCLE_STOP &&
      !sz_ui_pump_sync(session))
    return 0;
  return sk_encode_png(session->surface, out, out_len);
}

int sz_ui_snapshot_png_sync(SzUiSession *session, const char *path) {
  if (!session || !path)
    return 0;
  if (session->dirty && session->lifecycle != SZ_LIFECYCLE_STOP &&
      !sz_ui_pump_sync(session))
    return 0;
  return sk_encode_png_to_file(session->surface, path);
}

SzUiRuntimeKind sz_ui_session_kind(const SzUiSession *session) {
  return session ? session->cfg.kind : (SzUiRuntimeKind)0;
}

SzView *sz_ui_session_root(SzUiSession *session) {
  return session ? session->root : NULL;
}

SzA11ySnapshot *sz_ui_session_a11y_snapshot(SzUiSession *session) {
  if (!session || !session->root) return NULL;
  sz_view_layout(session->root, (float)session->cfg.width,
                  (float)session->cfg.height, session->theme);
  return sz_view_a11y_snapshot(session->root,
    (SzRect){0, 0, session->cfg.width, session->cfg.height});
}

int sz_ui_session_set_title(SzUiSession *session, const char *title) {
  char *n;
  if (!session)
    return 0;
  n = sz_strdup(title && title[0] ? title : "Scuzz Lang");
  sz_free(session->title_owned);
  session->title_owned = n;
  session->cfg.title = n;
#ifdef __EMSCRIPTEN__
  if (session->cfg.kind == SZ_UI_RUNTIME_WEB) sz_web_set_title(n);
#endif
  session_mark_dirty(session);
  return 1;
}

const char *sz_ui_session_title(const SzUiSession *session) {
  if (!session || !session->cfg.title || !session->cfg.title[0])
    return "Scuzz Lang";
  return session->cfg.title;
}

const char *sz_ui_default_title(void) {
  const char *env_title = getenv("SCUZZ_UI_TITLE");
  if (g_pending_title && g_pending_title[0])
    return g_pending_title;
  if (env_title && env_title[0])
    return env_title;
  return "Scuzz Lang";
}

static void *thunk_set_title(void *env) {
  SzString *s = (SzString *)env;
  const char *t = s ? sz_string_cstr(s) : "";
  if (g_live_session)
    sz_ui_session_set_title(g_live_session, t);
  else {
    sz_free(g_pending_title);
    g_pending_title = sz_strdup(t && t[0] ? t : "Scuzz Lang");
  }
  return NULL;
}

SzIo *sz_lang_ui_set_title(SzString *title) {
  if (!title)
    sz_panic("Ui.setTitle(null)");
  return sz_io_delay(thunk_set_title, title);
}

static SzView *live_first_editor(void) {
  SzView *eds[64];
  int n;
  if (!g_live_session || !g_live_session->root)
    return NULL;
  n = sz_view_collect_editors(g_live_session->root, eds, 64);
  return n > 0 ? eds[0] : NULL;
}

static void *thunk_set_editor_caret(void *env) {
  SzPair *p = (SzPair *)env;
  int64_t line = p ? sz_unbox_i64(p->left) : 1;
  int64_t col = p && p->right ? sz_unbox_i64(p->right) : 1;
  SzView *ed = live_first_editor();
  int off;
  if (!ed)
    return NULL;
  off = sz_view_editor_offset_at_line_col(ed, (int)line, (int)col);
  sz_view_set_editor_caret(ed, off);
  if (g_live_session)
    session_mark_dirty(g_live_session);
  return NULL;
}

SzIo *sz_lang_ui_set_editor_caret(int64_t line, int64_t col) {
  void *lb = sz_box_i64(line);
  void *cb = sz_box_i64(col);
  SzPair *p = sz_pair_new(lb, cb);
  SzIo *io;
  sz_release(lb);
  sz_release(cb);
  io = sz_io_delay(thunk_set_editor_caret, p);
  sz_release(p);
  return io;
}

static void *thunk_editor_caret(void *env) {
  SzView *ed;
  (void)env;
  ed = live_first_editor();
  return sz_box_i64(ed ? (int64_t)sz_view_editor_caret(ed) : 0);
}

SzIo *sz_lang_ui_editor_caret(void) { return sz_io_delay(thunk_editor_caret, NULL); }

static SzView *live_annotation_editor(void) {
  SzView *editor = live_first_editor();
  if (editor || !g_live_session) return editor;
  return sz_view_first_editor(g_live_session->root);
}

static void *thunk_set_editor_diagnostics(void *env) {
  SzList *marks = (SzList *)env;
  SzView *ed = live_annotation_editor();
  int n;
  int i;
  int *lines;
  int *sevs;
  SzList *p;
  if (!ed)
    return NULL;
  n = (int)sz_list_len(marks);
  if (n <= 0) {
    sz_view_editor_set_diagnostics(ed, NULL, NULL, 0);
    if (g_live_session)
      session_mark_dirty(g_live_session);
    return NULL;
  }
  lines = (int *)sz_alloc(sizeof(int) * (size_t)n);
  sevs = (int *)sz_alloc(sizeof(int) * (size_t)n);
  p = marks;
  for (i = 0; i < n && p && !sz_list_is_empty(p); i++) {
    SzPair *cell = (SzPair *)sz_list_head(p);
    lines[i] = cell ? (int)sz_unbox_i64(cell->left) : 1;
    sevs[i] = cell && cell->right ? (int)sz_unbox_i64(cell->right) : 1;
    if (lines[i] < 1)
      lines[i] = 1;
    if (sevs[i] < 1)
      sevs[i] = 1;
    p = sz_list_tail(p);
  }
  sz_view_editor_set_diagnostics(ed, lines, sevs, n);
  sz_free(lines);
  sz_free(sevs);
  if (g_live_session)
    session_mark_dirty(g_live_session);
  return NULL;
}

SzIo *sz_lang_ui_set_editor_diagnostics(SzList *marks) {
  /* Nil is NULL. Check JSON `[]` must clear marks, not panic. */
  return sz_io_delay(thunk_set_editor_diagnostics, marks);
}

static void *thunk_set_editor_tokens(void *env) {
  SzList *data = (SzList *)env;
  SzView *ed = live_annotation_editor();
  int n;
  int i;
  int *vals;
  SzList *p;
  if (!ed)
    return NULL;
  n = (int)sz_list_len(data);
  if (n <= 0) {
    sz_view_editor_set_tokens(ed, NULL, 0);
    if (g_live_session)
      session_mark_dirty(g_live_session);
    return NULL;
  }
  vals = (int *)sz_alloc(sizeof(int) * (size_t)n);
  p = data;
  for (i = 0; i < n && p && !sz_list_is_empty(p); i++) {
    vals[i] = (int)sz_unbox_i64(sz_list_head(p));
    p = sz_list_tail(p);
  }
  sz_view_editor_set_tokens(ed, vals, n);
  sz_free(vals);
  if (g_live_session)
    session_mark_dirty(g_live_session);
  return NULL;
}

SzIo *sz_lang_ui_set_editor_tokens(SzList *data) {
  return sz_io_delay(thunk_set_editor_tokens, data);
}

static void *thunk_set_editor_inlays(void *env) {
  SzList *hints = (SzList *)env;
  SzView *ed = live_annotation_editor();
  int n;
  int i;
  int *lines;
  int *cols;
  const char **labels;
  char **owned;
  SzList *p;
  if (!ed)
    return NULL;
  n = (int)sz_list_len(hints);
  if (n <= 0) {
    sz_view_editor_set_inlays(ed, NULL, NULL, NULL, 0);
    if (g_live_session)
      session_mark_dirty(g_live_session);
    return NULL;
  }
  lines = (int *)sz_alloc(sizeof(int) * (size_t)n);
  cols = (int *)sz_alloc(sizeof(int) * (size_t)n);
  labels = (const char **)sz_alloc(sizeof(char *) * (size_t)n);
  owned = (char **)sz_alloc(sizeof(char *) * (size_t)n);
  p = hints;
  for (i = 0; i < n && p && !sz_list_is_empty(p); i++) {
    SzPair *cell = (SzPair *)sz_list_head(p);
    SzPair *rest = cell ? (SzPair *)cell->right : NULL;
    SzString *lab = rest ? (SzString *)rest->right : NULL;
    lines[i] = cell ? (int)sz_unbox_i64(cell->left) : 0;
    cols[i] = rest ? (int)sz_unbox_i64(rest->left) : 0;
    owned[i] = sz_strdup(lab ? sz_string_cstr(lab) : "");
    labels[i] = owned[i];
    p = sz_list_tail(p);
  }
  sz_view_editor_set_inlays(ed, lines, cols, labels, n);
  for (i = 0; i < n; i++)
    sz_free(owned[i]);
  sz_free(owned);
  sz_free(lines);
  sz_free(cols);
  sz_free(labels);
  if (g_live_session)
    session_mark_dirty(g_live_session);
  return NULL;
}

SzIo *sz_lang_ui_set_editor_inlays(SzList *hints) {
  return sz_io_delay(thunk_set_editor_inlays, hints);
}

static void *thunk_set_editor_folds(void *env) {
  SzList *ranges = (SzList *)env;
  SzView *ed = live_annotation_editor();
  int n;
  int i;
  int *starts;
  int *ends;
  SzList *p;
  if (!ed)
    return NULL;
  n = (int)sz_list_len(ranges);
  if (n <= 0) {
    sz_view_editor_set_folds(ed, NULL, NULL, 0);
    if (g_live_session)
      session_mark_dirty(g_live_session);
    return NULL;
  }
  starts = (int *)sz_alloc(sizeof(int) * (size_t)n);
  ends = (int *)sz_alloc(sizeof(int) * (size_t)n);
  p = ranges;
  for (i = 0; i < n && p && !sz_list_is_empty(p); i++) {
    SzPair *cell = (SzPair *)sz_list_head(p);
    starts[i] = cell ? (int)sz_unbox_i64(cell->left) : 0;
    ends[i] = cell && cell->right ? (int)sz_unbox_i64(cell->right) : starts[i];
    p = sz_list_tail(p);
  }
  sz_view_editor_set_folds(ed, starts, ends, n);
  sz_free(starts);
  sz_free(ends);
  if (g_live_session)
    session_mark_dirty(g_live_session);
  return NULL;
}

SzIo *sz_lang_ui_set_editor_folds(SzList *ranges) {
  return sz_io_delay(thunk_set_editor_folds, ranges);
}

SzLifecyclePhase sz_ui_session_lifecycle(const SzUiSession *session) {
  return session ? session->lifecycle : SZ_LIFECYCLE_STOP;
}

int sz_ui_session_alive(const SzUiSession *session) {
  return session && session->lifecycle != SZ_LIFECYCLE_STOP;
}

void sz_ui_session_request_stop(SzUiSession *session) {
  if (!session)
    return;
  session->lifecycle = SZ_LIFECYCLE_STOP;
  session->keyboard_visible = 0;
}

int sz_ui_session_keyboard_visible(const SzUiSession *session) {
  return session ? session->keyboard_visible : 0;
}

unsigned sz_ui_session_pumps(const SzUiSession *session) {
  return session ? session->pumps : 0;
}

unsigned sz_ui_session_paints(const SzUiSession *session) {
  return session ? session->paints : 0;
}

int sz_ui_session_needs_paint(SzUiSession *session) {
  int busy;
  if (!session)
    return 0;
  pthread_mutex_lock(&session->bridge_lock);
  busy = session->dirty || session->bridge_head != NULL;
  pthread_mutex_unlock(&session->bridge_lock);
  return busy;
}

/* Resolve width, height, and scale from args or env. */
void sz_ui_resolve_headless_size(int *width, int *height, double *scale) {
  if (*width <= 0) {
    const char *w = getenv("SCUZZ_UI_WIDTH");
    *width = (w && atoi(w) > 0) ? atoi(w) : 200;
  }
  if (*height <= 0) {
    const char *h = getenv("SCUZZ_UI_HEIGHT");
    *height = (h && atoi(h) > 0) ? atoi(h) : 120;
  }
  if (scale) {
    const char *sc = getenv("SCUZZ_UI_SCALE");
    *scale = (sc && atof(sc) > 0.0) ? atof(sc) : 1.0;
  }
}

SzQuiesce sz_ui_quiesce(SzUiSession *session) {
  int idle = 0;
  int n;
  if (!session)
    return SZ_QUIESCE_SETTLED;
  for (n = 0; n < 64; n++) {
    int busy;
    pthread_mutex_lock(&session->bridge_lock);
    busy = session->dirty || session->bridge_head != NULL;
    pthread_mutex_unlock(&session->bridge_lock);
    if (!sz_ui_pump_sync(session))
      sz_panic("Ui.run quiesce pump failed");
    /* Let IO bridge posters run. Count work that arrived during the pump.
     * sched_yield can skip a runnable poster; wait 1 ms before an idle
     * sample so a live poster is visible. */
    sched_yield();
    pthread_mutex_lock(&session->bridge_lock);
    busy = busy || session->dirty || session->bridge_head != NULL;
    pthread_mutex_unlock(&session->bridge_lock);
    if (!busy) {
      struct timespec ts;
      ts.tv_sec = 0;
      ts.tv_nsec = 1000 * 1000;
      nanosleep(&ts, NULL);
      pthread_mutex_lock(&session->bridge_lock);
      busy = session->dirty || session->bridge_head != NULL;
      pthread_mutex_unlock(&session->bridge_lock);
    }
    if (busy)
      idle = 0;
    else {
      idle++;
      if (idle >= 2)
        return SZ_QUIESCE_SETTLED;
    }
  }
  return SZ_QUIESCE_BUDGET_TRIPPED;
}

void sz_ui_session_finish(SzUiSession *session) {
  const char *snap = getenv("SCUZZ_SNAPSHOT_PATH");
  const char *dump = getenv("SCUZZ_FUZZ_DUMP");
  if (snap && snap[0]) {
    if (!sz_ui_snapshot_png_sync(session, snap))
      sz_panic("headless snapshot failed");
    fprintf(stderr, "scuzz: wrote snapshot %s\n", snap);
  }
  if (dump && dump[0]) {
    /* Structural oracle: signal store + a11y + tap indices (not pixels). */
    SzString *views;
    if (!sz_ui_session_write_dump(session, dump))
      sz_panic("fuzz dump open failed");
    views = session && session->root ? sz_view_a11y_dump(session->root)
                                     : sz_string_from_cstr("");
    sz_property_stash_a11y(sz_string_cstr(views));
    sz_string_free(views);
    fprintf(stderr, "scuzz: wrote fuzz dump %s\n", dump);
  } else if (session && session->root) {
    /* Still stash a11y for residual properties under TESTRT without a dump path. */
    SzString *views = sz_view_a11y_dump(session->root);
    sz_property_stash_a11y(sz_string_cstr(views));
    sz_string_free(views);
  }
}

void sz_ui_session_focus_view(SzUiSession *session, SzView *view) {
  if (!session) return;
  uintptr_t id = sz_view_id(view);
  uintptr_t before = sz_view_id(sz_view_focused(session->root));
  sz_view_layout(session->root, (float)session->cfg.width,
                 (float)session->cfg.height, session->theme);
  view = sz_view_find(session->root, id);
  if (id && !view) return;
  sz_view_focus(session->root, view);
  if (before != sz_view_id(sz_view_focused(session->root))) sync_keyboard(session);
  session_mark_dirty(session);
}

void sz_ui_session_invalidate(SzUiSession *session) {
  if (session) session_mark_dirty(session);
}
