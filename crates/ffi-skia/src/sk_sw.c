#include "sk_capi.h"
#include <limits.h>
#include <float.h>
#include "png_enc.h"
#include "sk_gpu.h"
#ifndef __EMSCRIPTEN__
#include "sk_native_text.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <SheenBidi/SheenBidi.h>
#include "arabic_joining.h"
#include <math.h>
#endif

struct SkImage {
  int width, height;
  uint8_t *pixels;
  void *gpu_image;
};

struct SkPaint {
  SkColor color;
  float text_size;
};

typedef struct {
  double inv_a, inv_b, tx, ty, x0, y0, x1, y1;
} SwRotClip;

typedef struct {
  double inv_a, inv_b, tx, ty, scale;
  float x, y, w, h, radius;
} SwRRectClip;

typedef struct {
  int x0;
  int y0;
  int x1;
  int y1;
  int rclip_n;
  int rrclip_n;
  uint8_t *pixels;
  SkGpuTarget *target;
  uint8_t alpha;
  int layer;
  float a, b, tx, ty;
} SwSave;

struct SkCanvas {
  struct SkSurface *surface;
  int clip_x0;
  int clip_y0;
  int clip_x1;
  int clip_y1;
  float a, b, tx, ty;
  SwRotClip *rclips;
  int rclip_n;
  int rclip_cap;
  SwRRectClip *rrclips;
  int rrclip_n;
  int rrclip_cap;
  SwSave *saves; /* heap; grows on demand */
  int save_n;
  int save_cap;
  /* save() calls that failed to allocate. restore() eats them so the pair
   * count stays balanced. The clip stays as it was. */
  int save_dropped;
};

struct SkSurface {
  int width;
  int height;
  int gpu;
  uint8_t *pixels;     /* RGBA8888 CPU raster. NULL on a GPU surface. */
  SkGpuTarget *target; /* GPU framebuffer when gpu != 0 */
  SkCanvas canvas;     /* borrowed through sk_surface_get_canvas */
};

static unsigned cpu_paint_ops;

unsigned sk_sw_cpu_paint_ops(void) { return cpu_paint_ops; }

SkSurface *sk_surface_make_raster_n32_premul(int width, int height) {
  SkSurface *s;
  if (width <= 0 || height <= 0)
    return NULL;
  s = (SkSurface *)calloc(1, sizeof(SkSurface));
  if (!s)
    return NULL;
  s->width = width;
  s->height = height;
  s->pixels = (uint8_t *)calloc((size_t)width * (size_t)height, 4);
  if (!s->pixels) {
    free(s);
    return NULL;
  }
  s->canvas.surface = s;
  s->canvas.a = 1.f;
  s->canvas.clip_x0 = 0;
  s->canvas.clip_y0 = 0;
  s->canvas.clip_x1 = width;
  s->canvas.clip_y1 = height;
  return s;
}

SkSurface *sk_surface_make_gpu_n32_premul(int width, int height) {
  SkSurface *s;
  SkGpuTarget *target;
  if (width <= 0 || height <= 0)
    return NULL;
  if (!sk_gpu_available())
    return NULL;
  target = sk_gpu_target_new(width, height);
  if (!target)
    return NULL;
  s = (SkSurface *)calloc(1, sizeof(SkSurface));
  if (!s) {
    sk_gpu_target_free(target);
    return NULL;
  }
  s->width = width;
  s->height = height;
  s->gpu = 1;
  s->target = target;
  s->canvas.surface = s;
  s->canvas.a = 1.f;
  s->canvas.clip_x0 = 0;
  s->canvas.clip_y0 = 0;
  s->canvas.clip_x1 = width;
  s->canvas.clip_y1 = height;
  return s;
}

void sk_surface_unref(SkSurface *surface) {
  if (!surface)
    return;
  while (surface->canvas.save_n > 0 || surface->canvas.save_dropped > 0)
    sk_canvas_restore(&surface->canvas);
  if (surface->gpu)
    sk_gpu_target_free(surface->target);
  free(surface->canvas.rclips);
  free(surface->canvas.rrclips);
  free(surface->canvas.saves);
  free(surface->pixels);
  free(surface);
}

SkCanvas *sk_surface_get_canvas(SkSurface *surface) {
  return surface ? &surface->canvas : NULL;
}

int sk_surface_width(const SkSurface *surface) {
  return surface ? surface->width : 0;
}

int sk_surface_height(const SkSurface *surface) {
  return surface ? surface->height : 0;
}

const uint8_t *sk_surface_peek_pixels(const SkSurface *surface, size_t *out_size) {
  size_t n;
  if (!surface) {
    if (out_size)
      *out_size = 0;
    return NULL;
  }
  if (surface->gpu)
    return sk_gpu_read(surface->target, out_size);
  n = (size_t)surface->width * (size_t)surface->height * 4;
  if (out_size)
    *out_size = n;
  return surface->pixels;
}

static int sw_in_rclips(const SkCanvas *canvas, double px, double py) {
  for (int i = 0; i < canvas->rclip_n; i++) {
    const SwRotClip *rc = &canvas->rclips[i];
    double ux = px - rc->tx, uy = py - rc->ty;
    double lx = rc->inv_a * ux + rc->inv_b * uy;
    double ly = -rc->inv_b * ux + rc->inv_a * uy;
    if (!(lx >= rc->x0 && lx < rc->x1 && ly >= rc->y0 && ly < rc->y1)) return 0;
  }
  return 1;
}

static float sw_rrect_sdf(float px, float py, float x, float y, float w, float h,
                          float radius);
static float sw_coverage_from_sdf(float sdf);
static float sw_rrclip_coverage(const SkCanvas *canvas, double px, double py);

static void put_pixel(SkSurface *s, int x, int y, SkColor color) {
  uint8_t *p;
  float cov;
  if (!s || x < 0 || y < 0 || x >= s->width || y >= s->height)
    return;
  if (x < s->canvas.clip_x0 || y < s->canvas.clip_y0 || x >= s->canvas.clip_x1 ||
      y >= s->canvas.clip_y1)
    return;
  if (s->canvas.rclip_n > 0 && !sw_in_rclips(&s->canvas, x + .5, y + .5))
    return;
  cov = sw_rrclip_coverage(&s->canvas, x + .5, y + .5);
  if (!(cov > 0.f))
    return;
  if (cov < 1.f)
    color.a = (uint8_t)(color.a * cov + 0.5f);
  if (color.a == 0)
    return;
  p = s->pixels + ((size_t)y * (size_t)s->width + (size_t)x) * 4;
  if (color.a == 255) {
    p[0] = color.r;
    p[1] = color.g;
    p[2] = color.b;
    p[3] = 255;
  } else if (color.a == 0) {
    return;
  } else {
    uint8_t ia = (uint8_t)(255 - color.a);
    p[0] = (uint8_t)((color.r * color.a + p[0] * ia) / 255);
    p[1] = (uint8_t)((color.g * color.a + p[1] * ia) / 255);
    p[2] = (uint8_t)((color.b * color.a + p[2] * ia) / 255);
    /* SrcOver alpha: src_a + dst_a * (1 - src_a). Do not force opaque. A
     * translucent draw over a transparent clear keeps real alpha, like the
     * premul Skia backend. */
    p[3] = (uint8_t)(color.a + (p[3] * ia) / 255);
  }
}

/* Clear replaces pixels (Src mode), like SkCanvas::clear. It does not
 * blend. A clear to transparent erases the surface. Respects the clip.
 * The surface is premul, so a translucent clear stores r*a/255. */
void sk_canvas_clear(SkCanvas *canvas, SkColor color) {
  SkSurface *s;
  int x, y, x0, y0, x1, y1;
  uint8_t pr = color.r;
  uint8_t pg = color.g;
  uint8_t pb = color.b;
  if (!canvas || !canvas->surface)
    return;
  if (canvas->surface->gpu) {
    sk_gpu_clear(canvas->surface->target, canvas->clip_x0, canvas->clip_y0,
                 canvas->clip_x1, canvas->clip_y1, color.r, color.g, color.b,
                 color.a);
    return;
  }
  cpu_paint_ops++;
  if (color.a < 255) {
    pr = (uint8_t)((color.r * color.a) / 255);
    pg = (uint8_t)((color.g * color.a) / 255);
    pb = (uint8_t)((color.b * color.a) / 255);
  }
  s = canvas->surface;
  x0 = canvas->clip_x0 > 0 ? canvas->clip_x0 : 0;
  y0 = canvas->clip_y0 > 0 ? canvas->clip_y0 : 0;
  x1 = canvas->clip_x1 < s->width ? canvas->clip_x1 : s->width;
  y1 = canvas->clip_y1 < s->height ? canvas->clip_y1 : s->height;
  for (y = y0; y < y1; y++) {
    uint8_t *row = s->pixels + (size_t)y * (size_t)s->width * 4;
    for (x = x0; x < x1; x++) {
      uint8_t *p = row + (size_t)x * 4;
      p[0] = pr;
      p[1] = pg;
      p[2] = pb;
      p[3] = color.a;
    }
  }
}

/* Floor negative coordinates. Clamp before the integer conversion. */
static int sw_floor_int(double v) {
  if (!(v > (double)INT_MIN)) return INT_MIN;
  if (v >= (double)INT_MAX) return INT_MAX;
  int i = (int)v;
  return (double)i > v ? i - 1 : i;
}

static int sw_ceil_int(double v) {
  if (!(v > (double)INT_MIN)) return INT_MIN;
  if (v >= (double)INT_MAX) return INT_MAX;
  int i = (int)v;
  return (double)i < v ? i + 1 : i;
}

static double sw_det(const SkCanvas *canvas) {
  return (double)canvas->a * canvas->a + (double)canvas->b * canvas->b;
}

static void sw_quad_bounds(const SkCanvas *canvas, double x, double y, double w, double h,
                           double *min_x, double *min_y, double *max_x, double *max_y) {
  const double cx[4] = {x, x + w, x + w, x};
  const double cy[4] = {y, y, y + h, y + h};
  for (int i = 0; i < 4; i++) {
    double px = (double)canvas->a * cx[i] - (double)canvas->b * cy[i] + canvas->tx;
    double py = (double)canvas->b * cx[i] + (double)canvas->a * cy[i] + canvas->ty;
    if (i == 0 || px < *min_x) *min_x = px;
    if (i == 0 || py < *min_y) *min_y = py;
    if (i == 0 || px > *max_x) *max_x = px;
    if (i == 0 || py > *max_y) *max_y = py;
  }
}

typedef struct { double x, y, u, v; } SwVert;

static int sw_clip_plane(const SwVert *in, int in_n, SwVert *out,
                         double nx, double ny, double d) {
  if (in_n < 3) return 0;
  int out_n = 0;
  SwVert prev = in[in_n - 1];
  double prev_dist = nx * prev.x + ny * prev.y - d;
  for (int i = 0; i < in_n; i++) {
    SwVert cur = in[i];
    double cur_dist = nx * cur.x + ny * cur.y - d;
    if ((prev_dist >= 0.) != (cur_dist >= 0.)) {
      double denom = prev_dist - cur_dist;
      double t = denom != 0. ? prev_dist / denom : 0.;
      if (t < 0.) t = 0.;
      if (t > 1.) t = 1.;
      if (out_n < 64) {
        out[out_n++] = (SwVert){
          prev.x + (cur.x - prev.x) * t,
          prev.y + (cur.y - prev.y) * t,
          prev.u + (cur.u - prev.u) * t,
          prev.v + (cur.v - prev.v) * t,
        };
      }
    }
    if (cur_dist >= 0. && out_n < 64) out[out_n++] = cur;
    prev = cur;
    prev_dist = cur_dist;
  }
  return out_n >= 3 ? out_n : 0;
}

static int sw_clip_quad(const SkCanvas *canvas, double x, double y, double w, double h,
                        int sx0, int sy0, int sx1, int sy1, SwVert out[64]) {
  SwVert buf[64];
  const double cx[4] = {x, x + w, x + w, x};
  const double cy[4] = {y, y, y + h, y + h};
  const double cu[4] = {0., 1., 1., 0.};
  const double cv[4] = {0., 0., 1., 1.};
  int n = 4;
  for (int i = 0; i < 4; i++) {
    out[i] = (SwVert){
      (double)canvas->a * cx[i] - (double)canvas->b * cy[i] + canvas->tx,
      (double)canvas->b * cx[i] + (double)canvas->a * cy[i] + canvas->ty,
      cu[i], cv[i],
    };
  }
  for (int i = 0; i < canvas->rclip_n && n >= 3; i++) {
    const SwRotClip *rc = &canvas->rclips[i];
    double bx = rc->inv_a * rc->tx + rc->inv_b * rc->ty;
    double by = -rc->inv_b * rc->tx + rc->inv_a * rc->ty;
    n = sw_clip_plane(out, n, buf, rc->inv_a, rc->inv_b, bx + rc->x0);
    n = sw_clip_plane(buf, n, out, -rc->inv_a, -rc->inv_b, -(bx + rc->x1));
    n = sw_clip_plane(out, n, buf, -rc->inv_b, rc->inv_a, by + rc->y0);
    n = sw_clip_plane(buf, n, out, rc->inv_b, -rc->inv_a, -(by + rc->y1));
  }
  n = sw_clip_plane(out, n, buf, 1., 0., sx0);
  n = sw_clip_plane(buf, n, out, -1., 0., -sx1);
  n = sw_clip_plane(out, n, buf, 0., 1., sy0);
  return sw_clip_plane(buf, n, out, 0., -1., -sy1);
}

static void sw_draw_rect(SkCanvas *canvas, double x, double y, double w, double h,
                         const SkPaint *paint) {
  int x0, y0, x1, y1, ix, iy;
  double det;
  if (!canvas || !canvas->surface || !paint || !(w > 0) || !(h > 0))
    return;
  det = sw_det(canvas);
  if (!(det > 0.) || !isfinite(det)) return;
  int sx0 = canvas->clip_x0 > 0 ? canvas->clip_x0 : 0;
  int sy0 = canvas->clip_y0 > 0 ? canvas->clip_y0 : 0;
  int sx1 = canvas->clip_x1 < canvas->surface->width ? canvas->clip_x1 : canvas->surface->width;
  int sy1 = canvas->clip_y1 < canvas->surface->height ? canvas->clip_y1 : canvas->surface->height;
  if (sx0 >= sx1 || sy0 >= sy1) return;
  if ((canvas->a == 0.f || canvas->b == 0.f) && canvas->rclip_n == 0 &&
      canvas->rrclip_n == 0) {
    double min_x, min_y, max_x, max_y;
    sw_quad_bounds(canvas, x, y, w, h, &min_x, &min_y, &max_x, &max_y);
    x0 = sw_floor_int(min_x);
    y0 = sw_floor_int(min_y);
    x1 = sw_floor_int(max_x);
    y1 = sw_floor_int(max_y);
    if (x0 < sx0) x0 = sx0;
    if (y0 < sy0) y0 = sy0;
    if (x1 > sx1) x1 = sx1;
    if (y1 > sy1) y1 = sy1;
    if (x0 >= x1 || y0 >= y1) return;
    if (canvas->surface->gpu) {
      sk_gpu_fill_rect(canvas->surface->target, x0, y0, x1, y1, canvas->clip_x0,
                       canvas->clip_y0, canvas->clip_x1, canvas->clip_y1,
                       paint->color.r, paint->color.g, paint->color.b,
                       paint->color.a);
      return;
    }
    cpu_paint_ops++;
    for (iy = y0; iy < y1; iy++)
      for (ix = x0; ix < x1; ix++)
        put_pixel(canvas->surface, ix, iy, paint->color);
    return;
  }
  /* Rounded clips keep the axis-aligned fill. put_pixel applies coverage. */
  if (canvas->b == 0.f && canvas->a > 0.f && canvas->rclip_n == 0 &&
      canvas->rrclip_n > 0 && !canvas->surface->gpu) {
    double min_x, min_y, max_x, max_y;
    double inv_a = canvas->a / det, inv_b = canvas->b / det;
    sw_quad_bounds(canvas, x, y, w, h, &min_x, &min_y, &max_x, &max_y);
    x0 = sw_floor_int(min_x);
    y0 = sw_floor_int(min_y);
    x1 = sw_ceil_int(max_x);
    y1 = sw_ceil_int(max_y);
    if (x0 < sx0) x0 = sx0;
    if (y0 < sy0) y0 = sy0;
    if (x1 > sx1) x1 = sx1;
    if (y1 > sy1) y1 = sy1;
    if (x0 >= x1 || y0 >= y1) return;
    cpu_paint_ops++;
    for (iy = y0; iy < y1; iy++) {
      double uy = (iy + .5) - canvas->ty;
      for (ix = x0; ix < x1; ix++) {
        double ux = (ix + .5) - canvas->tx;
        double lx = inv_a * ux + inv_b * uy;
        double ly = -inv_b * ux + inv_a * uy;
        if (lx >= x && lx < x + w && ly >= y && ly < y + h)
          put_pixel(canvas->surface, ix, iy, paint->color);
      }
    }
    return;
  }
  if (canvas->surface->gpu && canvas->rrclip_n == 0) {
    SwVert poly[64];
    double xy[64 * 2];
    int n = sw_clip_quad(canvas, x, y, w, h, sx0, sy0, sx1, sy1, poly);
    if (n < 3) return;
    for (int i = 0; i < n; i++) { xy[i * 2] = poly[i].x; xy[i * 2 + 1] = poly[i].y; }
    sk_gpu_fill_poly(canvas->surface->target, xy, n, canvas->clip_x0,
                     canvas->clip_y0, canvas->clip_x1, canvas->clip_y1,
                     paint->color.r, paint->color.g, paint->color.b, paint->color.a);
    return;
  }
  double min_x, min_y, max_x, max_y;
  sw_quad_bounds(canvas, x, y, w, h, &min_x, &min_y, &max_x, &max_y);
  x0 = sw_floor_int(min_x);
  y0 = sw_floor_int(min_y);
  x1 = sw_ceil_int(max_x);
  y1 = sw_ceil_int(max_y);
  if (x0 < sx0) x0 = sx0;
  if (y0 < sy0) y0 = sy0;
  if (x1 > sx1) x1 = sx1;
  if (y1 > sy1) y1 = sy1;
  if (x0 >= x1 || y0 >= y1) return;
  if (!canvas->surface->gpu)
    cpu_paint_ops++;
  double inv_a = canvas->a / det, inv_b = canvas->b / det;
  for (iy = y0; iy < y1; iy++) {
    double uy = (iy + .5) - canvas->ty;
    for (ix = x0; ix < x1; ix++) {
      double ux = (ix + .5) - canvas->tx;
      double lx = inv_a * ux + inv_b * uy;
      double ly = -inv_b * ux + inv_a * uy;
      if (lx >= x && lx < x + w && ly >= y && ly < y + h) {
        if (canvas->surface->gpu) {
          SkColor color = paint->color;
          float cov = sw_rrclip_coverage(canvas, ix + .5, iy + .5);
          if (!(cov > 0.f))
            continue;
          if (cov < 1.f)
            color.a = (uint8_t)(color.a * cov + 0.5f);
          if (color.a)
            sk_gpu_fill_rect(canvas->surface->target, ix, iy, ix + 1, iy + 1,
                             canvas->clip_x0, canvas->clip_y0, canvas->clip_x1,
                             canvas->clip_y1, color.r, color.g, color.b, color.a);
        } else {
          put_pixel(canvas->surface, ix, iy, paint->color);
        }
      }
    }
  }
}

void sk_canvas_draw_rect(SkCanvas *canvas, float x, float y, float w, float h,
                         const SkPaint *paint) {
  sw_draw_rect(canvas, x, y, w, h, paint);
}

int sk_canvas_scale(SkCanvas *canvas, float factor, float pivot_x, float pivot_y) {
  if (!canvas || canvas->save_dropped || !(factor >= 0.f) || !isfinite(factor) ||
      !isfinite(pivot_x) || !isfinite(pivot_y)) return 0;
  double local_x = (double)pivot_x * (1. - factor);
  double local_y = (double)pivot_y * (1. - factor);
  double a = (double)canvas->a * factor;
  double b = (double)canvas->b * factor;
  double tx = canvas->tx + (double)canvas->a * local_x - (double)canvas->b * local_y;
  double ty = canvas->ty + (double)canvas->b * local_x + (double)canvas->a * local_y;
  if (fabs(local_x) > FLT_MAX || fabs(local_y) > FLT_MAX ||
      fabs(a) > FLT_MAX || fabs(b) > FLT_MAX || fabs(tx) > FLT_MAX || fabs(ty) > FLT_MAX) return 0;
  canvas->a = (float)a;
  canvas->b = (float)b;
  canvas->tx = (float)tx;
  canvas->ty = (float)ty;
  return 1;
}

static void sw_sincos_deg(double degrees, double *out_cos, double *out_sin) {
  double angle = fmod(degrees, 360.);
  if (angle < 0.) angle += 360.;
  if (angle == 0.) { *out_cos = 1.; *out_sin = 0.; return; }
  if (angle == 90.) { *out_cos = 0.; *out_sin = 1.; return; }
  if (angle == 180.) { *out_cos = -1.; *out_sin = 0.; return; }
  if (angle == 270.) { *out_cos = 0.; *out_sin = -1.; return; }
  double rad = angle * (3.14159265358979323846 / 180.);
  *out_cos = cos(rad);
  *out_sin = sin(rad);
}

int sk_canvas_rotate(SkCanvas *canvas, float degrees, float pivot_x, float pivot_y) {
  if (!canvas || canvas->save_dropped || !isfinite(degrees) ||
      !isfinite(pivot_x) || !isfinite(pivot_y)) return 0;
  double cs, sn;
  sw_sincos_deg(degrees, &cs, &sn);
  double local_x = (double)pivot_x - (cs * pivot_x - sn * pivot_y);
  double local_y = (double)pivot_y - (sn * pivot_x + cs * pivot_y);
  double a = (double)canvas->a * cs - (double)canvas->b * sn;
  double b = (double)canvas->b * cs + (double)canvas->a * sn;
  double tx = canvas->tx + (double)canvas->a * local_x - (double)canvas->b * local_y;
  double ty = canvas->ty + (double)canvas->b * local_x + (double)canvas->a * local_y;
  if (fabs(local_x) > FLT_MAX || fabs(local_y) > FLT_MAX ||
      fabs(a) > FLT_MAX || fabs(b) > FLT_MAX || fabs(tx) > FLT_MAX || fabs(ty) > FLT_MAX) return 0;
  canvas->a = (float)a;
  canvas->b = (float)b;
  canvas->tx = (float)tx;
  canvas->ty = (float)ty;
  return 1;
}

static int sw_save(SkCanvas *canvas) {
  if (!canvas) return 0;
  if (canvas->save_n >= canvas->save_cap) {
    int cap = canvas->save_cap ? canvas->save_cap * 2 : 16;
    SwSave *s = realloc(canvas->saves, (size_t)cap * sizeof *s);
    if (!s) return 0;
    canvas->saves = s;
    canvas->save_cap = cap;
  }
  SwSave *top = &canvas->saves[canvas->save_n++];
  *top = (SwSave){.x0 = canvas->clip_x0, .y0 = canvas->clip_y0,
    .x1 = canvas->clip_x1, .y1 = canvas->clip_y1, .rclip_n = canvas->rclip_n,
    .rrclip_n = canvas->rrclip_n,
    .a = canvas->a, .b = canvas->b, .tx = canvas->tx, .ty = canvas->ty};
  return 1;
}

void sk_canvas_save(SkCanvas *canvas) {
  if (canvas && !sw_save(canvas)) canvas->save_dropped++;
}

int sk_canvas_save_layer_alpha(SkCanvas *canvas, uint8_t alpha) {
  if (!canvas || !canvas->surface || canvas->save_dropped) return 0;
  SkSurface *s = canvas->surface;
  uint8_t *pixels = NULL;
  SkGpuTarget *target = NULL;
  if (s->gpu) target = sk_gpu_target_new(s->width, s->height);
  else pixels = calloc((size_t)s->width * (size_t)s->height, 4);
  if ((!pixels && !target) || !sw_save(canvas)) {
    free(pixels); sk_gpu_target_free(target); return 0;
  }
  SwSave *top = &canvas->saves[canvas->save_n - 1];
  top->layer = 1; top->alpha = alpha;
  top->pixels = s->pixels; top->target = s->target;
  s->pixels = pixels; s->target = target;
  return 1;
}

void sk_canvas_restore(SkCanvas *canvas) {
  if (!canvas) return;
  if (canvas->save_dropped > 0) { canvas->save_dropped--; return; }
  if (canvas->save_n <= 0) return;
  SwSave top = canvas->saves[--canvas->save_n];
  canvas->clip_x0 = top.x0; canvas->clip_y0 = top.y0;
  canvas->clip_x1 = top.x1; canvas->clip_y1 = top.y1;
  canvas->rclip_n = top.rclip_n;
  canvas->rrclip_n = top.rrclip_n;
  canvas->a = top.a; canvas->b = top.b; canvas->tx = top.tx; canvas->ty = top.ty;
  if (!top.layer) return;
  SkSurface *s = canvas->surface;
  uint8_t *pixels = s->pixels;
  SkGpuTarget *target = s->target;
  s->pixels = top.pixels; s->target = top.target;
  if (s->gpu) {
    sk_gpu_draw_target(s->target, target, top.alpha / 255.f,
      top.x0, top.y0, top.x1, top.y1);
    sk_gpu_target_free(target);
  } else {
    for (int y = top.y0; y < top.y1; y++) {
      for (int x = top.x0; x < top.x1; x++) {
        size_t offset = ((size_t)y * s->width + x) * 4;
        const uint8_t *src = pixels + offset;
        uint8_t *dst = s->pixels + offset;
        unsigned alpha = (src[3] * top.alpha + 127u) / 255u;
        for (int c = 0; c < 4; c++)
          dst[c] = (uint8_t)((src[c] * top.alpha + 127u) / 255u +
            (dst[c] * (255u - alpha) + 127u) / 255u);
      }
    }
    free(pixels);
  }
}

void sk_canvas_clip_rect(SkCanvas *canvas, float x, float y, float w, float h) {
  int x0, y0, x1, y1;
  double det, min_x, min_y, max_x, max_y;
  if (!canvas)
    return;
  det = sw_det(canvas);
  if (!(w > 0.f) || !(h > 0.f) || !(det > 0.) || !isfinite(det)) {
    canvas->clip_x1 = canvas->clip_x0;
    canvas->clip_y1 = canvas->clip_y0;
    return;
  }
  sw_quad_bounds(canvas, x, y, w, h, &min_x, &min_y, &max_x, &max_y);
  x0 = sw_floor_int(min_x);
  y0 = sw_floor_int(min_y);
  if (canvas->a == 0.f || canvas->b == 0.f) {
    x1 = sw_floor_int(max_x);
    y1 = sw_floor_int(max_y);
  } else {
    x1 = sw_ceil_int(max_x);
    y1 = sw_ceil_int(max_y);
    if (canvas->rclip_n >= canvas->rclip_cap) {
      int cap = canvas->rclip_cap ? canvas->rclip_cap * 2 : 8;
      SwRotClip *grown = realloc(canvas->rclips, (size_t)cap * sizeof *grown);
      if (grown) { canvas->rclips = grown; canvas->rclip_cap = cap; }
    }
    if (canvas->rclip_n < canvas->rclip_cap) {
      canvas->rclips[canvas->rclip_n++] = (SwRotClip){
        .inv_a = canvas->a / det, .inv_b = canvas->b / det,
        .tx = canvas->tx, .ty = canvas->ty,
        .x0 = x, .y0 = y, .x1 = (double)x + w, .y1 = (double)y + h,
      };
    }
  }
  if (x0 > canvas->clip_x0)
    canvas->clip_x0 = x0;
  if (y0 > canvas->clip_y0)
    canvas->clip_y0 = y0;
  if (x1 < canvas->clip_x1)
    canvas->clip_x1 = x1;
  if (y1 < canvas->clip_y1)
    canvas->clip_y1 = y1;
}

void sk_canvas_clip_rrect(SkCanvas *canvas, float x, float y, float w, float h,
                          float radius) {
  double det;
  if (!canvas)
    return;
  det = sw_det(canvas);
  if (!(w > 0.f) || !(h > 0.f) || !(det > 0.) || !isfinite(det)) {
    canvas->clip_x1 = canvas->clip_x0;
    canvas->clip_y1 = canvas->clip_y0;
    return;
  }
  sk_canvas_clip_rect(canvas, x, y, w, h);
  if (!(radius >= 0.5f) || !isfinite(radius))
    return;
  if (radius * 2.f > w)
    radius = w * 0.5f;
  if (radius * 2.f > h)
    radius = h * 0.5f;
  if (canvas->rrclip_n >= canvas->rrclip_cap) {
    int cap = canvas->rrclip_cap ? canvas->rrclip_cap * 2 : 8;
    SwRRectClip *grown = realloc(canvas->rrclips, (size_t)cap * sizeof *grown);
    if (!grown)
      return;
    canvas->rrclips = grown;
    canvas->rrclip_cap = cap;
  }
  canvas->rrclips[canvas->rrclip_n++] = (SwRRectClip){
      .inv_a = canvas->a / det,
      .inv_b = canvas->b / det,
      .tx = canvas->tx,
      .ty = canvas->ty,
      .scale = sqrt(det),
      .x = x,
      .y = y,
      .w = w,
      .h = h,
      .radius = radius,
  };
}

#ifdef __EMSCRIPTEN__
/* Use the same browser font for text measurement and rasterization. */
EM_JS(int, web_text_direction, (const char *text, int bytes), {
  const source = UTF8ToString(Number(text), bytes);
  let ascii = true;
  for (let i = 0; i < source.length; i++) if (source.charCodeAt(i) > 127) { ascii = false; break; }
  if (ascii) return 0;
  const cache = Module.scuzzDirections || (Module.scuzzDirections = new Map());
  if (cache.has(source)) return cache.get(source);
  let probe = Module.scuzzDirectionProbe;
  if (!probe) {
    probe = Module.scuzzDirectionProbe = document.createElement('span');
    probe.dir = 'auto'; probe.setAttribute('aria-hidden', 'true');
    Object.assign(probe.style, {position: 'fixed', visibility: 'hidden', width: '0', height: '0', overflow: 'hidden'});
    document.body.append(probe);
  }
  probe.textContent = source;
  const rtl = Number(getComputedStyle(probe).direction === 'rtl');
  probe.textContent = '';
  if (source.length <= 256) {
    if (cache.size >= 128) cache.delete(cache.keys().next().value);
    cache.set(source, rtl);
  }
  return rtl;
});

EM_JS(float, web_text_width, (const char *text, int bytes, float size, int style, int rtl, int force, int joins, int arabic), {
  const scale = Module.scuzzTextScale || 1;
  const canvas = Module.scuzzTextCanvas || (Module.scuzzTextCanvas = document.createElement('canvas'));
  const context = canvas.getContext('2d', {willReadFrequently: true});
  context.direction = rtl ? 'rtl' : 'ltr'; context.textAlign = 'left';
  context.font = Module.scuzzFont(style, size / scale, arabic);
  const source = UTF8ToString(Number(text), bytes);
  Module.loadTextFonts(source);
  Module.scuzzRunSource ||= source => Array.from(source).filter(point => {
    const cp = point.codePointAt(0);
    return !(cp >= 0x202a && cp <= 0x202e || cp >= 0x2066 && cp <= 0x2069);
  }).join("");
  /* Arabic letter mark keeps edge joiners in the browser shaping run under an override. */
  Module.scuzzShapingSource ||= (source, rtl, joins) => {
    const clean = Module.scuzzRunSource(source);
    const fence = joins || clean.includes("\u200d") ? "\u061c" : "";
    const wrap = text => "\u202e" + fence + text + fence + "\u202c";
    if (rtl) return wrap(((joins & 1) ? "\u200d" : "") + clean + ((joins & 2) ? "\u200d" : ""));
    const segmenter = Module.scuzzSegmenter || (Module.scuzzSegmenter = new Intl.Segmenter('und', {granularity: 'grapheme'}));
    const parts = [];
    for (const {segment} of segmenter.segment(clean)) {
      const arabic = /\\p{Script_Extensions=Arabic}/u.test(segment);
      if (parts.length && parts.at(-1).arabic === arabic) parts.at(-1).text.push(segment);
      else parts.push({arabic, text: [segment]});
    }
    /* Shape Arabic in visual order. Keep other scripts in the LTR run. */
    return "\u202d" + parts.map((part, i) => part.arabic ? wrap(
      ((i === parts.length - 1 && (joins & 2)) ? "\u200d" : "") + part.text.reverse().join("") +
      ((i === 0 && (joins & 1)) ? "\u200d" : "")) : part.text.join("")).join("") + "\u202c";
  };
  const widths = Module.scuzzWidths || (Module.scuzzWidths = new Map());
  const widthKey = source + '\0' + size + '\0' + style + '\0' + rtl + '\0' + force + '\0' + joins + '\0' + arabic + '\0' + scale + '\0' + context.font;
  if (widths.has(widthKey)) return widths.get(widthKey);
  const shaped = force ? Module.scuzzShapingSource(source, rtl, joins) : source;
  const width = context.measureText(shaped).width * scale;
  if (widths.size >= 4096) widths.delete(widths.keys().next().value);
  widths.set(widthKey, width);
  return width;
});

EM_JS(void, web_text_pixels, (const char *text, float size, float ca, float cb, float ox, float oy, int style, int width, int height, float x, float y, uint8_t *pixels, int rtl, int force, int joins, int arabic), {
  const scale = Module.scuzzTextScale || 1;
  /* Keep a default paint canvas. Measure creates scuzzTextCanvas with willReadFrequently.
   * WebKit changes Arabic coverage when that flag is set. */
  const canvas = Module.scuzzPaintCanvas || (Module.scuzzPaintCanvas = document.createElement('canvas'));
  canvas.width = width;
  canvas.height = height;
  const context = canvas.getContext('2d');
  context.direction = rtl ? 'rtl' : 'ltr'; context.textAlign = 'left';
  context.font = Module.scuzzFont(style, size / scale, arabic);
  context.fillStyle = '#ffffff';
  const source = UTF8ToString(Number(text));
  const shaped = force ? Module.scuzzShapingSource(source, rtl, joins) : source;
  if (cb === 0 && ca > 0) {
    const matrix = scale * ca;
    context.setTransform(matrix, 0, 0, matrix, 0, 0);
    context.fillText(shaped, x / matrix, y / matrix);
  } else {
    context.setTransform(scale * ca, scale * cb, -scale * cb, scale * ca, ox, oy);
    context.fillText(shaped, x / scale, y / scale);
  }
  HEAPU8.set(context.getImageData(0, 0, width, height).data, Number(pixels));
});

typedef struct WebGlyphMask {
  char *text;
  float size, factor, local_x, local_y;
  int style, rtl, force, joins, arabic;
  int width, height;
  uint8_t *alpha;
  struct WebGlyphMask *next;
} WebGlyphMask;

static WebGlyphMask *web_glyph_masks;
static int web_glyph_mask_n;

#ifdef __EMSCRIPTEN__
static void web_span_width_clear(void);
#endif

void sk_web_text_cache_clear(void) {
  WebGlyphMask *mask = web_glyph_masks;
  while (mask) {
    WebGlyphMask *next = mask->next;
    free(mask->text);
    free(mask->alpha);
    free(mask);
    mask = next;
  }
  web_glyph_masks = NULL;
  web_glyph_mask_n = 0;
#ifdef __EMSCRIPTEN__
  web_span_width_clear();
#endif
}

static WebGlyphMask *web_glyph_mask_find(const char *text, float size, float factor,
                                         float local_x, float local_y, int style,
                                         int rtl, int force, int joins, int arabic,
                                         int width, int height) {
  for (WebGlyphMask *mask = web_glyph_masks; mask; mask = mask->next) {
    if (mask->size == size && mask->factor == factor && mask->local_x == local_x &&
        mask->local_y == local_y && mask->style == style && mask->rtl == rtl &&
        mask->force == force && mask->joins == joins && mask->arabic == arabic &&
        mask->width == width && mask->height == height && strcmp(mask->text, text) == 0)
      return mask;
  }
  return NULL;
}

static WebGlyphMask *web_glyph_mask_store(const char *text, float size, float factor,
                                          float local_x, float local_y, int style,
                                          int rtl, int force, int joins, int arabic,
                                          int width, int height, const uint8_t *pixels) {
  WebGlyphMask *mask;
  size_t n = (size_t)width * (size_t)height;
  if (web_glyph_mask_n >= 512) sk_web_text_cache_clear();
  mask = (WebGlyphMask *)calloc(1, sizeof *mask);
  if (!mask) return NULL;
  mask->text = (char *)malloc(strlen(text) + 1);
  if (mask->text) memcpy(mask->text, text, strlen(text) + 1);
  mask->alpha = (uint8_t *)malloc(n);
  if (!mask->text || !mask->alpha) {
    free(mask->text);
    free(mask->alpha);
    free(mask);
    return NULL;
  }
  for (size_t i = 0; i < n; i++) mask->alpha[i] = pixels[i * 4 + 3];
  mask->size = size;
  mask->factor = factor;
  mask->local_x = local_x;
  mask->local_y = local_y;
  mask->style = style;
  mask->rtl = rtl;
  mask->force = force;
  mask->joins = joins;
  mask->arabic = arabic;
  mask->width = width;
  mask->height = height;
  mask->next = web_glyph_masks;
  web_glyph_masks = mask;
  web_glyph_mask_n++;
  return mask;
}

static void web_blit_glyph_mask(SkCanvas *canvas, const WebGlyphMask *mask,
                                int left, int top, SkColor color) {
  SkSurface *surface = canvas->surface;
  int fast = canvas->rclip_n == 0 && canvas->rrclip_n == 0;
  for (int row = 0; row < mask->height; row++) {
    int py = top + row;
    if (py < canvas->clip_y0 || py >= canvas->clip_y1 || py < 0 || py >= surface->height)
      continue;
    for (int col = 0; col < mask->width; col++) {
      uint8_t cover = mask->alpha[row * mask->width + col];
      int px = left + col;
      SkColor ink = color;
      if (!cover || px < canvas->clip_x0 || px >= canvas->clip_x1 || px < 0 || px >= surface->width)
        continue;
      ink.a = (uint8_t)((unsigned)ink.a * cover / 255);
      if (!ink.a) continue;
      if (fast) {
        uint8_t *p = surface->pixels + ((size_t)py * (size_t)surface->width + (size_t)px) * 4;
        if (ink.a == 255) {
          p[0] = ink.r; p[1] = ink.g; p[2] = ink.b; p[3] = 255;
        } else {
          uint8_t ia = (uint8_t)(255 - ink.a);
          p[0] = (uint8_t)((ink.r * ink.a + p[0] * ia) / 255);
          p[1] = (uint8_t)((ink.g * ink.a + p[1] * ia) / 255);
          p[2] = (uint8_t)((ink.b * ink.a + p[2] * ia) / 255);
          p[3] = (uint8_t)(ink.a + (p[3] * ia) / 255);
        }
      } else {
        put_pixel(surface, px, py, ink);
      }
    }
  }
}

EM_JS(void, web_text_bitmap, (const char *text, float size, float factor, float local_x, float local_y, int style, int width, int height, uint8_t *pixels, int rtl, int force, int joins, int arabic), {
  const scale = Module.scuzzTextScale || 1;
  const source = UTF8ToString(Number(text));
  const font = Module.scuzzFont(style, size / scale, arabic);
  const key = source + '\0' + size + '\0' + factor + '\0' + local_x + '\0' + local_y + '\0' + style + '\0' + width + '\0' + height + '\0' + rtl + '\0' + force + '\0' + joins + '\0' + arabic + '\0' + scale + '\0' + font;
  const cache = Module.scuzzBitmaps || (Module.scuzzBitmaps = new Map());
  let data = cache.get(key);
  if (!data) {
    /* Keep a default paint canvas. Measure creates scuzzTextCanvas with willReadFrequently.
     * WebKit changes Arabic coverage when that flag is set. */
    const canvas = Module.scuzzPaintCanvas || (Module.scuzzPaintCanvas = document.createElement('canvas'));
    canvas.width = width;
    canvas.height = height;
    const context = canvas.getContext('2d');
    context.direction = rtl ? 'rtl' : 'ltr'; context.textAlign = 'left';
    context.font = font;
    context.fillStyle = '#ffffff';
    const shaped = force ? Module.scuzzShapingSource(source, rtl, joins) : source;
    const matrix = scale * factor;
    context.setTransform(matrix, 0, 0, matrix, 0, 0);
    context.fillText(shaped, local_x / matrix, local_y / matrix);
    data = new Uint8ClampedArray(context.getImageData(0, 0, width, height).data);
    if (cache.size >= 512) cache.delete(cache.keys().next().value);
    cache.set(key, data);
  } else {
    cache.delete(key);
    cache.set(key, data);
  }
  HEAPU8.set(data, Number(pixels));
});
#endif

#ifdef __EMSCRIPTEN__
EM_JS(void, web_span_metrics, (const char *text, int bytes, float size, int style, int rtl, int force, int joins, int arabic, float *out), {
  const scale = Module.scuzzTextScale || 1;
  const canvas = Module.scuzzTextCanvas || (Module.scuzzTextCanvas = document.createElement('canvas'));
  const context = canvas.getContext('2d');
  context.direction = rtl ? 'rtl' : 'ltr'; context.textAlign = 'left';
  context.font = Module.scuzzFont(style, size / scale, arabic);
  const source = UTF8ToString(Number(text), bytes);
  const spans = Module.scuzzSpans || (Module.scuzzSpans = new Map());
  const spanKey = source + '\0' + size + '\0' + style + '\0' + rtl + '\0' + force + '\0' + joins + '\0' + arabic + '\0' + scale + '\0' + context.font;
  let ascent, descent;
  if (spans.has(spanKey)) {
    const cached = spans.get(spanKey);
    ascent = cached[0]; descent = cached[1];
  } else {
    const shaped = force ? Module.scuzzShapingSource(source, rtl, joins) : source;
    const metrics = context.measureText(shaped);
    ascent = Math.max(0, metrics.actualBoundingBoxAscent) * scale;
    descent = Math.max(0, metrics.actualBoundingBoxDescent) * scale;
    if (spans.size >= 4096) spans.delete(spans.keys().next().value);
    spans.set(spanKey, [ascent, descent]);
  }
  HEAPF32[Number(out) / 4] = ascent;
  HEAPF32[Number(out) / 4 + 1] = descent;
});
#endif

#ifdef __EMSCRIPTEN__
static unsigned web_joining_type(SBCodepoint cp) {
  unsigned type = sk_joining_type(cp);
  if (type != JOINING_TYPE_X) return type;
  SBGeneralCategory category = SBCodepointGetGeneralCategory(cp);
  return category == SBGeneralCategoryMN || category == SBGeneralCategoryME || category == SBGeneralCategoryCF ?
    JOINING_TYPE_T : JOINING_TYPE_U;
}

static int web_arabic_joiner(SBCodepoint cp) {
  return SBCodepointGetScript(cp) == SBScriptARAB || cp == 0x200d || cp == 0x640;
}

static int web_join_boundary(SkTextRange range, size_t boundary, int before, int rtl) {
  SBCodepointSequence sequence = {SBStringEncodingUTF8, (void *)range.source, range.bytes};
  SBCodepoint left = 0, right = 0;
  unsigned left_type = JOINING_TYPE_U, right_type = JOINING_TYPE_U;
  size_t left_at = range.line_start, right_at = range.line_end;
  for (SBUInteger at = range.line_start; at < range.line_end;) {
    size_t start = at;
    SBCodepoint cp = SBCodepointSequenceGetCodepointAt(&sequence, &at);
    unsigned type = web_joining_type(cp);
    if (type == JOINING_TYPE_T) continue;
    if (start < boundary) { left = cp; left_type = type; left_at = start; }
    else { right = cp; right_type = type; right_at = start; break; }
  }
  if (before ? right_at >= range.end : left_at < range.start) return 0;
  if (!rtl) { unsigned type = left_type; left_type = right_type; right_type = type; }
  return web_arabic_joiner(left) && web_arabic_joiner(right) &&
    (left_type == JOINING_TYPE_L || left_type == JOINING_TYPE_D) &&
    (right_type == JOINING_TYPE_R || right_type == JOINING_TYPE_D);
}

static int web_join_context(SkTextRange range, size_t start, size_t end, int rtl) {
  int before = start == range.start && start > range.line_start && web_join_boundary(range, start, 1, rtl);
  int after = end == range.end && end < range.line_end && web_join_boundary(range, end, 0, rtl);
  return before | (after << 1);
}

static int web_arabic_font(SBCodepoint cp) {
  SBGeneralCategory category = SBCodepointGetGeneralCategory(cp);
  return SBCodepointGetScript(cp) == SBScriptARAB || (cp >= 0x600 && cp <= 0x6ff) ||
    cp == 0x640 || cp == 0x200c || cp == 0x200d || category == SBGeneralCategoryMN ||
    category == SBGeneralCategoryME || category == SBGeneralCategoryCF;
}

typedef struct WebTextRun { size_t start, end; int rtl, joins, arabic; float x, width; } WebTextRun;
typedef struct WebTextLayout { WebTextRun *runs; size_t count; float width; } WebTextLayout;

static WebTextLayout web_text_layout(SkTextRange range, float size, int style) {
  WebTextLayout layout = {0};
  if (!range.source || range.start >= range.end || !sk_text_valid(range) || range.bytes > INT_MAX) return layout;
  SBCodepointSequence sequence = {SBStringEncodingUTF8, (void *)range.source, range.bytes};
  SBAlgorithmRef algorithm = SBAlgorithmCreate(&sequence);
  if (!algorithm) return layout;
  int failed = 0;
  for (SBUInteger offset = 0; offset < range.line_end;) {
    SBParagraphRef paragraph = SBAlgorithmCreateParagraph(algorithm, offset, range.bytes - offset, SBLevelDefaultLTR);
    if (!paragraph) { failed = 1; break; }
    SBUInteger length = SBParagraphGetLength(paragraph);
    SBUInteger start = offset > range.line_start ? offset : range.line_start;
    SBUInteger end = offset + length < range.line_end ? offset + length : range.line_end;
    SBLineRef line = end > start ? SBParagraphCreateLine(paragraph, start, end - start) : NULL;
    if (line) {
      size_t count = SBLineGetRunCount(line);
      const SBRun *runs = SBLineGetRunsPtr(line);
      SBScriptLocatorRef locator = SBScriptLocatorCreate();
      if (!locator) failed = 1;
      for (size_t i = 0; i < count && !failed; i++) {
        size_t first = layout.count;
        SBScriptLocatorLoadCodepoints(locator, &sequence);
        while (SBScriptLocatorMoveNext(locator)) {
          const SBScriptAgent *script = SBScriptLocatorGetAgent(locator);
          size_t start = runs[i].offset > range.start ? runs[i].offset : range.start;
          size_t end = runs[i].offset + runs[i].length < range.end ? runs[i].offset + runs[i].length : range.end;
          if (start < script->offset) start = script->offset;
          if (end > script->offset + script->length) end = script->offset + script->length;
          if (start >= end) continue;
          for (SBUInteger part = start; part < end;) {
            SBUInteger at = part;
            SBCodepoint cp = SBCodepointSequenceGetCodepointAt(&sequence, &at);
            int arabic = script->script == SBScriptARAB && web_arabic_font(cp);
            /* Keep isolate controls as shaping boundaries. */
            int isolate = cp >= 0x2066 && cp <= 0x2069;
            while (at < end && !isolate) {
              SBUInteger next = at;
              SBCodepoint cp = SBCodepointSequenceGetCodepointAt(&sequence, &next);
              int font = script->script == SBScriptARAB && web_arabic_font(cp);
              if (font != arabic || (cp >= 0x2066 && cp <= 0x2069)) break;
              at = next;
            }
            WebTextRun *grown = layout.count < SIZE_MAX / sizeof(WebTextRun) ?
              realloc(layout.runs, (layout.count + 1) * sizeof(WebTextRun)) : NULL;
            if (!grown) { failed = 1; break; }
            layout.runs = grown;
            SkTextRange context = range;
            context.line_start = runs[i].offset;
            context.line_end = runs[i].offset + runs[i].length;
            layout.runs[layout.count++] = (WebTextRun){part, at,
              runs[i].level & 1, web_join_context(context, part, at, runs[i].level & 1), arabic, 0.f, 0.f};
            part = at;
          }
        }
        if (runs[i].level & 1) for (size_t j = 0; j < (layout.count - first) / 2; j++) {
          WebTextRun swap = layout.runs[first + j];
          layout.runs[first + j] = layout.runs[layout.count - 1 - j];
          layout.runs[layout.count - 1 - j] = swap;
        }
        for (size_t j = first; j < layout.count; j++) {
          WebTextRun *run = &layout.runs[j];
          run->x = layout.width;
          run->width = web_text_width(range.source + run->start, (int)(run->end - run->start), size, style, run->rtl, 1, run->joins, run->arabic);
          layout.width += run->width;
        }
      }
      if (locator) SBScriptLocatorRelease(locator);
      SBLineRelease(line);
    }
    SBParagraphRelease(paragraph);
    if (!length || failed) break;
    offset += length;
  }
  SBAlgorithmRelease(algorithm);
  if (failed) { free(layout.runs); return (WebTextLayout){0}; }
  return layout;
}
#endif

float sk_font_measure_string(const char *text, float font_px) {
#ifdef __EMSCRIPTEN__
  return text ? web_text_width(text, (int)strlen(text), font_px > 0.f ? font_px : 8.f, 0, web_text_direction(text, (int)strlen(text)), 0, 0, 0) : 0.f;
#else
  return text ? sk_native_text_measure(sk_text_range(text, strlen(text)), font_px, 0) : 0.f;
#endif
}

#ifndef __EMSCRIPTEN__
typedef struct { SkCanvas *canvas; SkColor color; } NativeTextPaint;

static void native_text_coverage(void *data, int x, int y, int count, const uint8_t *coverage) {
  NativeTextPaint *paint = data;
  SkSurface *surface = paint->canvas->surface;
  for (int i = 0; i < count;) {
    if (paint->canvas->rclip_n > 0 && !sw_in_rclips(paint->canvas, x + i + .5, y + .5)) {
      i++;
      continue;
    }
    SkColor color = paint->color;
    color.a = (uint8_t)((unsigned)color.a * coverage[i] / 255);
    if (surface->gpu) {
      float rcov = sw_rrclip_coverage(paint->canvas, x + i + .5, y + .5);
      if (!(rcov > 0.f)) {
        i++;
        continue;
      }
      if (rcov < 1.f)
        color.a = (uint8_t)(color.a * rcov + 0.5f);
      int end = i + 1;
      while (end < count && coverage[end] == coverage[i] &&
             (paint->canvas->rclip_n == 0 || sw_in_rclips(paint->canvas, x + end + .5, y + .5)) &&
             paint->canvas->rrclip_n == 0)
        end++;
      if (color.a) sk_gpu_fill_rect(surface->target, x + i, y, x + end, y + 1,
        paint->canvas->clip_x0, paint->canvas->clip_y0, paint->canvas->clip_x1, paint->canvas->clip_y1,
        color.r, color.g, color.b, color.a);
      i = end;
    } else {
      put_pixel(surface, x + i, y, color);
      i++;
    }
  }
}

static void draw_native_span(SkCanvas *canvas, SkTextRange range, float x, float y,
                              const SkPaint *paint, int style) {
  if (!canvas || !canvas->surface || !paint) return;
  if (!canvas->surface->gpu) cpu_paint_ops++;
  NativeTextPaint data = {canvas, paint->color};
  sk_native_text_draw(range, paint->text_size, style,
    (double)x * canvas->a - (double)y * canvas->b + canvas->tx,
    (double)x * canvas->b + (double)y * canvas->a + canvas->ty,
    canvas->a, canvas->b,
    canvas->clip_x0, canvas->clip_y0, canvas->clip_x1, canvas->clip_y1, native_text_coverage, &data);
}
#endif

static void draw_styled_string(SkCanvas *canvas, const char *text, float x, float y,
                                const SkPaint *paint, int style, int direction, int joins, int arabic) {
  double det;
  if (!canvas || !canvas->surface || !paint || !text || !isfinite(x) || !isfinite(y))
    return;
  det = sw_det(canvas);
  if (!(det > 0.) || !isfinite(det)) return;
#ifndef __EMSCRIPTEN__
  (void)direction; (void)joins; (void)arabic;
  draw_native_span(canvas, sk_text_range(text, strlen(text)), x, y, paint, style);
#else
  float size = paint->text_size > 0.f ? paint->text_size : 8.f;
  cpu_paint_ops++;
  {
    int rtl = direction < 0 ? web_text_direction(text, (int)strlen(text)) : direction;
    int force = direction >= 0;
    float advance_width = web_text_width(text, (int)strlen(text), size, style, rtl, force, joins, arabic);
    float metrics[2];
    web_span_metrics(text, (int)strlen(text), size, style, rtl, force, joins, arabic, metrics);
    int left, right, top, bottom;
    float draw_x, draw_y, ox = 0.f, oy = 0.f;
    if (canvas->b == 0.f && canvas->a > 0.f) {
      float factor = canvas->a;
      float ascent = metrics[0] * factor, descent = metrics[1] * factor;
      advance_width *= factor;
      draw_x = (float)((double)x * factor + canvas->tx);
      draw_y = (float)((double)y * factor + canvas->ty);
      float render_size = size * factor;
      if (!isfinite(render_size) || !isfinite(draw_x) || !isfinite(draw_y)) return;
      /* Keep ink off the bitmap edge. WebKit clips fillText at the canvas edge. */
      float margin = fmaxf(1.f, factor) + 1.f;
      double raw_left = floor((double)draw_x - (double)render_size);
      double raw_right = ceil((double)draw_x + (double)advance_width + (double)render_size);
      double raw_top = floor((double)draw_y - (double)ascent) - (double)margin;
      double raw_bottom = ceil((double)draw_y + (double)descent) + (double)margin;
      double raw_w = raw_right - raw_left, raw_h = raw_bottom - raw_top;
      /* A huge scale must not allocate an unclipped glyph bitmap. */
      if (!(raw_w > 0.) || !(raw_h > 0.) || raw_w > 4096. || raw_h > 4096. ||
          raw_w * raw_h > 4096. * 4096.) {
        left = (int)fmaxf(canvas->clip_x0, fminf(canvas->clip_x1, (float)raw_left));
        right = (int)fmaxf(canvas->clip_x0, fminf(canvas->clip_x1, (float)raw_right));
        top = (int)fmaxf(canvas->clip_y0, fminf(canvas->clip_y1, (float)raw_top));
        bottom = (int)fmaxf(canvas->clip_y0, fminf(canvas->clip_y1, (float)raw_bottom));
        int width = right - left, height = bottom - top;
        float local_x = draw_x - (float)left, local_y = draw_y - (float)top;
        uint8_t *pixels;
        if (width < 1 || height < 1) return;
        pixels = malloc((size_t)width * (size_t)height * 4);
        if (!pixels) return;
        web_text_bitmap(text, size, factor, local_x, local_y, style, width, height, pixels, rtl, force, joins, arabic);
        for (int row = 0; row < height; row++) {
          for (int col = 0; col < width; col++) {
            SkColor color = paint->color;
            color.a = (uint8_t)((unsigned)color.a * pixels[(row * width + col) * 4 + 3] / 255);
            put_pixel(canvas->surface, left + col, top + row, color);
          }
        }
        free(pixels);
        return;
      }
      left = (int)raw_left;
      right = (int)raw_right;
      top = (int)raw_top;
      bottom = (int)raw_bottom;
      int width = right - left, height = bottom - top;
      float local_x = draw_x - left, local_y = draw_y - top;
      WebGlyphMask *mask;
      if (width < 1 || height < 1) return;
      mask = web_glyph_mask_find(text, size, factor, local_x, local_y, style, rtl, force, joins, arabic, width, height);
      if (!mask) {
        uint8_t *pixels = malloc((size_t)width * height * 4);
        if (!pixels) return;
        web_text_bitmap(text, size, factor, local_x, local_y, style, width, height, pixels, rtl, force, joins, arabic);
        mask = web_glyph_mask_store(text, size, factor, local_x, local_y, style, rtl, force, joins, arabic, width, height, pixels);
        free(pixels);
        if (!mask) return;
      }
      web_blit_glyph_mask(canvas, mask, left, top, paint->color);
      return;
    } else {
      double scale = sqrt(det);
      double render_size = size * scale;
      if (!isfinite(render_size)) return;
      double margin = fmax(1., 2. / scale);
      double min_x, min_y, max_x, max_y;
      sw_quad_bounds(canvas, (double)x - size, (double)y - metrics[0] - margin,
                     (double)advance_width + 2. * size, (double)metrics[0] + metrics[1] + 2. * margin,
                     &min_x, &min_y, &max_x, &max_y);
      left = sw_floor_int(min_x);
      right = sw_ceil_int(max_x);
      top = sw_floor_int(min_y);
      bottom = sw_ceil_int(max_y);
      if (left < canvas->clip_x0) left = canvas->clip_x0;
      if (right > canvas->clip_x1) right = canvas->clip_x1;
      if (top < canvas->clip_y0) top = canvas->clip_y0;
      if (bottom > canvas->clip_y1) bottom = canvas->clip_y1;
      if (left < 0) left = 0;
      if (top < 0) top = 0;
      if (right > canvas->surface->width) right = canvas->surface->width;
      if (bottom > canvas->surface->height) bottom = canvas->surface->height;
      ox = canvas->tx - left;
      oy = canvas->ty - top;
      draw_x = x;
      draw_y = y;
    }
    int width = right - left, height = bottom - top;
    if (width < 1 || height < 1) return;
    uint8_t *pixels = malloc((size_t)width * height * 4);
    if (!pixels) return;
    web_text_pixels(text, size, canvas->a, canvas->b, ox, oy, style, width, height, draw_x, draw_y, pixels, rtl, force, joins, arabic);
    for (int row = 0; row < height; row++) {
      for (int col = 0; col < width; col++) {
        SkColor color = paint->color;
        color.a = (uint8_t)((unsigned)color.a * pixels[(row * width + col) * 4 + 3] / 255);
        put_pixel(canvas->surface, left + col, top + row, color);
      }
    }
    free(pixels);
    return;
  }
#endif
}

void sk_canvas_draw_string(SkCanvas *canvas, const char *text, float x, float y,
                           const SkPaint *paint) {
  draw_styled_string(canvas, text, x, y, paint, 0, -1, 0, 0);
}

#ifdef __EMSCRIPTEN__
EM_JS(void, web_font_metrics, (float size, int style, float *out), {
  const scale = Module.scuzzTextScale || 1;
  const canvas = Module.scuzzTextCanvas || (Module.scuzzTextCanvas = document.createElement('canvas'));
  const context = canvas.getContext('2d', {willReadFrequently: true});
  context.font = Module.scuzzFont(style, size / scale, 0);
  const boxes = Module.scuzzFontBoxes || (Module.scuzzFontBoxes = new Map());
  const boxKey = size + '\0' + style + '\0' + scale + '\0' + context.font;
  let ascent, descent;
  if (boxes.has(boxKey)) {
    const cached = boxes.get(boxKey);
    ascent = cached[0]; descent = cached[1];
  } else {
    const metrics = context.measureText('Mg');
    ascent = (metrics.fontBoundingBoxAscent ?? size / scale) * scale;
    descent = (metrics.fontBoundingBoxDescent ?? size / scale * 0.25) * scale;
    boxes.set(boxKey, [ascent, descent]);
  }
  HEAPF32[Number(out) / 4] = ascent;
  HEAPF32[Number(out) / 4 + 1] = descent;
});
#endif

#ifdef __EMSCRIPTEN__
EM_JS(void, web_cluster_breaks, (const char *text, int bytes, uint8_t *breaks), {
  const source = UTF8ToString(Number(text), bytes);
  Module.loadTextFonts(source);
  const cache = Module.scuzzBreaks || (Module.scuzzBreaks = new Map());
  let marks = cache.get(source);
  if (!marks) {
    const segmenter = Module.scuzzSegmenter || (Module.scuzzSegmenter = new Intl.Segmenter('und', {granularity: 'grapheme'}));
    const encoder = new TextEncoder();
    marks = new Uint8Array(bytes + 1);
    let offset = 0;
    for (const {segment} of segmenter.segment(source)) {
      marks[offset] = 1;
      offset += encoder.encode(segment).length;
    }
    marks[bytes] = 1;
    if (cache.size >= 1024) cache.delete(cache.keys().next().value);
    cache.set(source, marks);
  }
  HEAPU8.set(marks, Number(breaks));
});
#endif

#ifdef __EMSCRIPTEN__
EM_JS(void, web_text_positions, (const char *text, int bytes, float size, int style, int rtl, int joins, int arabic, float advance, float *leading, float *trailing), {
  const scale = Module.scuzzTextScale || 1;
  const source = UTF8ToString(Number(text), bytes);
  const font = Module.scuzzFont(style, size / scale, arabic);
  const cache = Module.scuzzPositions || (Module.scuzzPositions = new Map());
  const key = source + '\0' + size + '\0' + style + '\0' + rtl + '\0' + joins + '\0' + arabic + '\0' + advance + '\0' + scale + '\0' + font;
  let cached = cache.get(key);
  if (!cached) {
    let probe = Module.scuzzPositionProbe;
    if (!probe) {
      probe = Module.scuzzPositionProbe = document.createElement('span');
      probe.setAttribute('aria-hidden', 'true');
      Object.assign(probe.style, {position: 'fixed', left: '0', top: '0', visibility: 'hidden', whiteSpace: 'pre', pointerEvents: 'none', unicodeBidi: 'bidi-override'});
      document.body.append(probe);
    }
    const runText = ((joins & 1) ? "\u200d" : "") + Module.scuzzRunSource(source) + ((joins & 2) ? "\u200d" : "");
    probe.style.font = font; probe.dir = rtl ? "rtl" : "ltr"; probe.textContent = runText;
    const bounds = probe.getBoundingClientRect(), origin = bounds.left;
    const range = document.createRange(), node = probe.firstChild;
    /* WebKit Range carets snap to integers. Canvas measure keeps fractions.
     * Arabic joining still needs Range so a prefix keeps the run context. */
    const useMeasure = !arabic && !joins;
    const measure = Module.scuzzTextCanvas || (Module.scuzzTextCanvas = document.createElement('canvas'));
    const context = measure.getContext('2d');
    context.font = font; context.direction = rtl ? 'rtl' : 'ltr';
    const full = useMeasure ? context.measureText(runText).width : bounds.width;
    const factor = full > 0 ? advance / full : 1;
    const caret = unit => {
      if (unit === ((joins & 1) ? 1 : 0)) return rtl ? advance : 0;
      if (unit === runText.length - ((joins & 2) ? 1 : 0)) return rtl ? 0 : advance;
      if (useMeasure) {
        const prefix = context.measureText(runText.slice(0, unit)).width;
        return (rtl ? full - prefix : prefix) * factor;
      }
      range.setStart(node, unit); range.collapse(true);
      return (range.getBoundingClientRect().left - origin) * factor;
    };
    const segmenter = Module.scuzzSegmenter || (Module.scuzzSegmenter = new Intl.Segmenter('und', {granularity: 'grapheme'}));
    const encoder = new TextEncoder();
    const lead = new Float32Array(bytes);
    const trail = new Float32Array(bytes);
    let byte = 0, unit = (joins & 1) ? 1 : 0, last = rtl ? advance : 0;
    for (const {segment} of segmenter.segment(source)) {
      const display = Module.scuzzRunSource(segment);
      let a = last, b = last;
      if (runText && display.length) {
        a = caret(unit);
        unit += display.length;
        b = caret(unit);
      }
      const length = encoder.encode(segment).length;
      for (let i = 0; i < length; i++) {
        lead[byte + i] = a;
        trail[byte + i] = b;
      }
      byte += length; last = b;
    }
    probe.textContent = '';
    cached = {lead, trail};
    if (cache.size >= 2048) cache.delete(cache.keys().next().value);
    cache.set(key, cached);
  }
  HEAPF32.set(cached.lead, Number(leading) / 4);
  HEAPF32.set(cached.trail, Number(trailing) / 4);
});
#endif

void sk_font_text_positions(SkTextRange range, float font_px, int style, float *leading, float *trailing) {
  if (!sk_text_valid(range)) return;
  const char *text = range.source ? range.source + range.start : NULL;
  size_t bytes = range.end - range.start;
  if (!leading || !trailing || bytes > INT32_MAX) return;
  memset(leading, 0, (bytes + 1) * sizeof(float));
  memset(trailing, 0, (bytes + 1) * sizeof(float));
  if (!text) return;
#ifdef __EMSCRIPTEN__
  WebTextLayout layout = web_text_layout(range, font_px, style);
  for (size_t i = 0; i < layout.count; i++) {
    const WebTextRun *run = &layout.runs[i];
    size_t start = run->start - range.start, end = run->end - range.start;
    web_text_positions(range.source + run->start, (int)(run->end - run->start), font_px, style, run->rtl, run->joins, run->arabic, run->width,
      leading + start, trailing + start);
    for (size_t byte = start; byte < end; byte++) { leading[byte] += run->x; trailing[byte] += run->x; }
  }
  if (bytes) leading[bytes] = trailing[bytes] = trailing[bytes - 1];
  free(layout.runs);
#else
  sk_native_text_positions(range, font_px, style, leading, trailing);
#endif
}

void sk_text_cluster_breaks(const char *text, size_t bytes, uint8_t *breaks) {
  if (!breaks || bytes == SIZE_MAX) return;
  memset(breaks, 0, bytes + 1);
  breaks[0] = breaks[bytes] = 1;
  if (!text) return;
#ifdef __EMSCRIPTEN__
  if (bytes <= INT32_MAX) web_cluster_breaks(text, (int)bytes, breaks);
#else
  sk_native_text_breaks(text, bytes, breaks);
#endif
}

void sk_font_metrics(float font_px, int style, float *ascent, float *descent) {
  if (font_px <= 0.f) font_px = 8.f;
#ifdef __EMSCRIPTEN__
  float metrics[2];
  web_font_metrics(font_px, style, metrics);
  if (ascent) *ascent = metrics[0];
  if (descent) *descent = metrics[1];
#else
  sk_native_text_metrics(font_px, style, ascent, descent);
#endif
}



void sk_font_span_metrics(SkTextRange range, float font_px, int style, float *ascent, float *descent) {
  if (!sk_text_valid(range)) return;
  const char *text = range.source ? range.source + range.start : NULL;
  size_t bytes = range.end - range.start;
  float metrics[2];
  sk_font_metrics(font_px, style, &metrics[0], &metrics[1]);
#ifdef __EMSCRIPTEN__
  (void)text; (void)bytes;
  WebTextLayout layout = web_text_layout(range, font_px, style);
  metrics[0] = metrics[1] = 0.f;
  for (size_t i = 0; i < layout.count; i++) {
    const WebTextRun *run = &layout.runs[i];
    float bounds[2];
    web_span_metrics(range.source + run->start, (int)(run->end - run->start), font_px > 0.f ? font_px : 8.f,
      style, run->rtl, 1, run->joins, run->arabic, bounds);
    metrics[0] = fmaxf(metrics[0], bounds[0]); metrics[1] = fmaxf(metrics[1], bounds[1]);
  }
  free(layout.runs);
#else
  (void)text; (void)bytes;
  if (!(style & SK_TEXT_MONO)) sk_native_text_span_metrics(range, font_px, style, &metrics[0], &metrics[1]);
#endif
  if (ascent) *ascent = metrics[0];
  if (descent) *descent = metrics[1];
}

#ifdef __EMSCRIPTEN__
typedef struct WebSpanWidth {
  char *text;
  int bytes;
  float size;
  int style;
  float width;
  struct WebSpanWidth *next;
} WebSpanWidth;

static WebSpanWidth *web_span_widths[256];
static int web_span_width_n;

static unsigned web_span_hash(const char *text, int bytes, float size, int style) {
  unsigned h = 2166136261u;
  int i;
  for (i = 0; i < bytes; i++)
    h = (h ^ (unsigned char)text[i]) * 16777619u;
  h ^= (unsigned)(size * 16.f + 0.5f);
  h ^= (unsigned)style * 16777619u;
  return h & 255u;
}

static void web_span_width_clear(void) {
  int i;
  for (i = 0; i < 256; i++) {
    WebSpanWidth *entry = web_span_widths[i];
    while (entry) {
      WebSpanWidth *next = entry->next;
      free(entry->text);
      free(entry);
      entry = next;
    }
    web_span_widths[i] = NULL;
  }
  web_span_width_n = 0;
}

static int web_span_width_find(const char *text, int bytes, float size, int style,
                               float *width) {
  unsigned slot = web_span_hash(text, bytes, size, style);
  WebSpanWidth *entry;
  for (entry = web_span_widths[slot]; entry; entry = entry->next) {
    if (entry->bytes == bytes && entry->size == size && entry->style == style &&
        memcmp(entry->text, text, (size_t)bytes) == 0) {
      *width = entry->width;
      return 1;
    }
  }
  return 0;
}

static void web_span_width_store(const char *text, int bytes, float size, int style,
                                 float width) {
  unsigned slot;
  WebSpanWidth *entry;
  if (web_span_width_n >= 2048)
    web_span_width_clear();
  entry = (WebSpanWidth *)calloc(1, sizeof *entry);
  if (!entry)
    return;
  entry->text = (char *)malloc((size_t)bytes + 1);
  if (!entry->text) {
    free(entry);
    return;
  }
  memcpy(entry->text, text, (size_t)bytes);
  entry->text[bytes] = 0;
  entry->bytes = bytes;
  entry->size = size;
  entry->style = style;
  entry->width = width;
  slot = web_span_hash(text, bytes, size, style);
  entry->next = web_span_widths[slot];
  web_span_widths[slot] = entry;
  web_span_width_n++;
}
#endif

float sk_font_measure_span(SkTextRange range, float font_px, int style) {
  if (!sk_text_valid(range)) return 0.f;
  const char *text = range.source ? range.source + range.start : NULL;
  size_t bytes = range.end - range.start;
  if (!text) return 0.f;
  if (font_px <= 0.f) font_px = 8.f;
#ifdef __EMSCRIPTEN__
  float cached;
  if (bytes <= INT_MAX &&
      web_span_width_find(text, (int)bytes, font_px, style, &cached))
    return cached;
  WebTextLayout layout = web_text_layout(range, font_px, style);
  float width = layout.width;
  free(layout.runs);
  if (bytes <= INT_MAX)
    web_span_width_store(text, (int)bytes, font_px, style, width);
  return width;
#else
  (void)bytes;
  return sk_native_text_measure(range, font_px, style);
#endif
}

void sk_canvas_draw_span(SkCanvas *canvas, SkTextRange range,
                         float x, float y, const SkPaint *paint, int style) {
  if (!sk_text_valid(range)) return;
  const char *text = range.source ? range.source + range.start : NULL;
  size_t bytes = range.end - range.start;
  if (!text || bytes == SIZE_MAX || !paint) return;
#ifdef __EMSCRIPTEN__
  WebTextLayout layout = web_text_layout(range, paint->text_size, style);
  for (size_t i = 0; i < layout.count; i++) {
    const WebTextRun *run = &layout.runs[i];
    size_t length = run->end - run->start;
    char *copy = malloc(length + 1);
    if (!copy) continue;
    memcpy(copy, range.source + run->start, length); copy[length] = 0;
    draw_styled_string(canvas, copy, x + run->x, y, paint, style, run->rtl, run->joins, run->arabic);
    free(copy);
  }
  free(layout.runs);
#else
  draw_native_span(canvas, range, x, y, paint, style);
#endif
  if (style & SK_TEXT_UNDERLINE) {
    float width = sk_font_measure_span(range, paint->text_size, style);
    sk_canvas_draw_rect(canvas, x, y + paint->text_size * 0.1f, width,
                         fmaxf(1.f, paint->text_size / 16.f), paint);
  }
}

SkPaint *sk_paint_new(void) {
  SkPaint *p = (SkPaint *)calloc(1, sizeof(SkPaint));
  if (!p)
    return NULL;
  p->color = sk_color_rgba(0, 0, 0, 255);
  p->text_size = 8.f;
  return p;
}

void sk_paint_delete(SkPaint *paint) { free(paint); }

void sk_paint_set_color(SkPaint *paint, SkColor color) {
  if (paint)
    paint->color = color;
}

void sk_paint_set_text_size(SkPaint *paint, float size) {
  if (paint)
    paint->text_size = size > 0.f ? size : 8.f;
}

float sk_paint_get_text_size(const SkPaint *paint) {
  return paint ? paint->text_size : 8.f;
}

int sk_encode_png(const SkSurface *surface, uint8_t **out_bytes, size_t *out_len) {
  uint8_t *mem;
  uint8_t *straight = NULL;
  size_t len = 0;
  size_t px_len = 0;
  size_t i;
  const uint8_t *px;
  if (!surface || !out_bytes || !out_len)
    return 0;
  px = sk_surface_peek_pixels(surface, &px_len);
  if (!px)
    return 0;
  /* Pixels are premul. PNG stores straight alpha. Unpremultiply first. */
  for (i = 3; i < px_len; i += 4) {
    if (px[i] != 255)
      break;
  }
  if (i < px_len) {
    size_t j;
    straight = (uint8_t *)malloc(px_len);
    if (!straight)
      return 0;
    memcpy(straight, px, px_len);
    for (j = 0; j + 3 < px_len; j += 4) {
      unsigned a = straight[j + 3];
      if (a == 0) {
        straight[j] = 0;
        straight[j + 1] = 0;
        straight[j + 2] = 0;
      } else if (a < 255) {
        straight[j] = (uint8_t)((straight[j] * 255u + a / 2) / a);
        straight[j + 1] = (uint8_t)((straight[j + 1] * 255u + a / 2) / a);
        straight[j + 2] = (uint8_t)((straight[j + 2] * 255u + a / 2) / a);
      }
    }
    px = straight;
  }
  mem = sz_png_encode_rgba(px, surface->width, surface->height,
                           surface->width * 4, &len);
  free(straight);
  if (!mem)
    return 0;
  *out_bytes = mem;
  *out_len = len;
  return 1;
}

int sk_encode_png_to_file(const SkSurface *surface, const char *path) {
  uint8_t *bytes = NULL;
  size_t len = 0;
  FILE *f;
  size_t n;
  if (!path || !sk_encode_png(surface, &bytes, &len))
    return 0;
  f = fopen(path, "wb");
  if (!f) {
    free(bytes);
    return 0;
  }
  n = fwrite(bytes, 1, len, f);
  fclose(f);
  free(bytes);
  return n == len;
}

float sk_font_measure_string_mono(const char *text, float font_px) {
#ifdef __EMSCRIPTEN__
  return text ? web_text_width(text, (int)strlen(text), font_px > 0.f ? font_px : 8.f, SK_TEXT_MONO, web_text_direction(text, (int)strlen(text)), 0, 0, 0) : 0.f;
#else
  return text ? sk_native_text_measure(sk_text_range(text, strlen(text)), font_px, SK_TEXT_MONO) : 0.f;
#endif
}

void sk_canvas_draw_string_mono(SkCanvas *canvas, const char *text, float x,
                                float y, const SkPaint *paint) {
  draw_styled_string(canvas, text, x, y, paint, SK_TEXT_MONO, -1, 0, 0);
}

SkImage *sk_image_make_rgba(const uint8_t *pixels, int width, int height) {
  if (!pixels || width < 1 || height < 1 || width > 4096 || height > 4096)
    return NULL;
  SkImage *image = (SkImage *)calloc(1, sizeof *image);
  if (!image)
    return NULL;
  image->pixels = (uint8_t *)malloc((size_t)width * height * 4);
  if (!image->pixels) {
    free(image);
    return NULL;
  }
  image->width = width;
  image->height = height;
  memcpy(image->pixels, pixels, (size_t)width * height * 4);
  return image;
}
void sk_image_unref(SkImage *image) {
  if (!image)
    return;
  if (image->gpu_image)
    sk_gpu_image_free(image->gpu_image);
  free(image->pixels);
  free(image);
}
int sk_image_width(const SkImage *image) { return image ? image->width : 0; }
int sk_image_height(const SkImage *image) { return image ? image->height : 0; }

void sk_canvas_draw_image(SkCanvas *canvas, const SkImage *image, float x,
                          float y, float w, float h, float opacity) {
  double det;
  if (!canvas || !canvas->surface || !image || !(w > 0.f) || !(h > 0.f) ||
      !(opacity > 0.f) || !isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h))
    return;
  det = sw_det(canvas);
  if (!(det > 0.) || !isfinite(det)) return;
  if (opacity > 1.f)
    opacity = 1.f;
  if (canvas->b == 0.f && canvas->a > 0.f && canvas->rclip_n == 0 &&
      canvas->rrclip_n == 0) {
    double dx = (double)x * canvas->a + canvas->tx;
    double dy = (double)y * canvas->a + canvas->ty;
    double dw = (double)w * canvas->a, dh = (double)h * canvas->a;
    if (canvas->surface->gpu) {
      SkImage *cached = (SkImage *)image;
      if (!cached->gpu_image)
        cached->gpu_image = sk_gpu_image_new(image->pixels, image->width, image->height);
      sk_gpu_draw_image(canvas->surface->target, cached->gpu_image, dx, dy, dw, dh,
                         opacity, canvas->clip_x0, canvas->clip_y0,
                         canvas->clip_x1, canvas->clip_y1);
      return;
    }
    SkSurface *surface = canvas->surface;
    double left = fmax(0., fmax(canvas->clip_x0, dx));
    double top = fmax(0., fmax(canvas->clip_y0, dy));
    double right = fmin(surface->width, fmin(canvas->clip_x1, dx + dw));
    double bottom = fmin(surface->height, fmin(canvas->clip_y1, dy + dh));
    if (!(right > left) || !(bottom > top))
      return;
    int x0 = (int)ceil(left - 0.5), y0 = (int)ceil(top - 0.5);
    int x1 = (int)ceil(right - 0.5), y1 = (int)ceil(bottom - 0.5);
    cpu_paint_ops++;
    for (int py = y0; py < y1; py++) {
      float sy = fminf(image->height - 1.f, fmaxf(0.f, (py + 0.5 - dy) * image->height / dh - 0.5f));
      int iy = (int)sy, jy = iy + 1 < image->height ? iy + 1 : iy;
      float fy = sy - iy;
      for (int px = x0; px < x1; px++) {
        float sx = fminf(image->width - 1.f, fmaxf(0.f, (px + 0.5 - dx) * image->width / dw - 0.5f));
        int ix = (int)sx, jx = ix + 1 < image->width ? ix + 1 : ix;
        float fx = sx - ix;
        const uint8_t *a = image->pixels + ((size_t)iy * image->width + ix) * 4;
        const uint8_t *b = image->pixels + ((size_t)iy * image->width + jx) * 4;
        const uint8_t *c = image->pixels + ((size_t)jy * image->width + ix) * 4;
        const uint8_t *d = image->pixels + ((size_t)jy * image->width + jx) * 4;
        uint8_t rgba[4];
        for (int channel = 0; channel < 4; channel++) {
          float upper = a[channel] + (b[channel] - a[channel]) * fx;
          float lower = c[channel] + (d[channel] - c[channel]) * fx;
          rgba[channel] = (uint8_t)((upper + (lower - upper) * fy) * opacity + 0.5f);
        }
        uint8_t *pixel = surface->pixels + ((size_t)py * surface->width + px) * 4;
        unsigned inverse = 255u - rgba[3];
        for (int channel = 0; channel < 4; channel++)
          pixel[channel] = (uint8_t)(rgba[channel] + (pixel[channel] * inverse + 127u) / 255u);
      }
    }
    return;
  }
  SkSurface *surface = canvas->surface;
  int sx0 = canvas->clip_x0 > 0 ? canvas->clip_x0 : 0;
  int sy0 = canvas->clip_y0 > 0 ? canvas->clip_y0 : 0;
  int sx1 = canvas->clip_x1 < surface->width ? canvas->clip_x1 : surface->width;
  int sy1 = canvas->clip_y1 < surface->height ? canvas->clip_y1 : surface->height;
  if (sx0 >= sx1 || sy0 >= sy1) return;
  if (surface->gpu && canvas->rrclip_n == 0) {
    SkImage *cached = (SkImage *)image;
    if (!cached->gpu_image)
      cached->gpu_image = sk_gpu_image_new(image->pixels, image->width, image->height);
    SwVert poly[64];
    double xyuv[64 * 4];
    int n = sw_clip_quad(canvas, x, y, w, h, sx0, sy0, sx1, sy1, poly);
    if (n < 3) return;
    for (int i = 0; i < n; i++) {
      xyuv[i * 4] = poly[i].x;
      xyuv[i * 4 + 1] = poly[i].y;
      xyuv[i * 4 + 2] = poly[i].u;
      xyuv[i * 4 + 3] = poly[i].v;
    }
    sk_gpu_draw_image_poly(surface->target, cached->gpu_image, xyuv, n, opacity,
                           canvas->clip_x0, canvas->clip_y0, canvas->clip_x1, canvas->clip_y1);
    return;
  }
  double min_x, min_y, max_x, max_y;
  sw_quad_bounds(canvas, x, y, w, h, &min_x, &min_y, &max_x, &max_y);
  int x0 = sw_floor_int(min_x), y0 = sw_floor_int(min_y);
  int x1 = sw_ceil_int(max_x), y1 = sw_ceil_int(max_y);
  if (x0 < sx0) x0 = sx0;
  if (y0 < sy0) y0 = sy0;
  if (x1 > sx1) x1 = sx1;
  if (y1 > sy1) y1 = sy1;
  if (x0 >= x1 || y0 >= y1) return;
  if (!surface->gpu)
    cpu_paint_ops++;
  double inv_a = canvas->a / det, inv_b = canvas->b / det;
  for (int py = y0; py < y1; py++) {
    double uy = (py + .5) - canvas->ty;
    for (int px = x0; px < x1; px++) {
      float rcov;
      if (canvas->rclip_n > 0 && !sw_in_rclips(canvas, px + .5, py + .5)) continue;
      rcov = sw_rrclip_coverage(canvas, px + .5, py + .5);
      if (!(rcov > 0.f)) continue;
      double ux = (px + .5) - canvas->tx;
      double lx = inv_a * ux + inv_b * uy;
      double ly = -inv_b * ux + inv_a * uy;
      if (!(lx >= x && lx < (double)x + w && ly >= y && ly < (double)y + h)) continue;
      float sx = fminf(image->width - 1.f, fmaxf(0.f, (float)((lx - x) * image->width / w - .5)));
      float sy = fminf(image->height - 1.f, fmaxf(0.f, (float)((ly - y) * image->height / h - .5)));
      int ix = (int)sx, jx = ix + 1 < image->width ? ix + 1 : ix;
      int iy = (int)sy, jy = iy + 1 < image->height ? iy + 1 : iy;
      float fx = sx - ix, fy = sy - iy;
      const uint8_t *a = image->pixels + ((size_t)iy * image->width + ix) * 4;
      const uint8_t *b = image->pixels + ((size_t)iy * image->width + jx) * 4;
      const uint8_t *c = image->pixels + ((size_t)jy * image->width + ix) * 4;
      const uint8_t *d = image->pixels + ((size_t)jy * image->width + jx) * 4;
      uint8_t rgba[4];
      for (int channel = 0; channel < 4; channel++) {
        float upper = a[channel] + (b[channel] - a[channel]) * fx;
        float lower = c[channel] + (d[channel] - c[channel]) * fx;
        rgba[channel] = (uint8_t)((upper + (lower - upper) * fy) * opacity + 0.5f);
      }
      if (rcov < 1.f)
        rgba[3] = (uint8_t)(rgba[3] * rcov + 0.5f);
      if (surface->gpu) {
        if (rgba[3])
          sk_gpu_fill_rect(surface->target, px, py, px + 1, py + 1, canvas->clip_x0,
                           canvas->clip_y0, canvas->clip_x1, canvas->clip_y1,
                           rgba[0], rgba[1], rgba[2], rgba[3]);
        continue;
      }
      uint8_t *pixel = surface->pixels + ((size_t)py * surface->width + px) * 4;
      unsigned inverse = 255u - rgba[3];
      for (int channel = 0; channel < 4; channel++)
        pixel[channel] = (uint8_t)(rgba[channel] + (pixel[channel] * inverse + 127u) / 255u);
    }
  }
}

static float sw_clamp_radius(float radius, float w, float h) {
  if (!(radius > 0.f) || !isfinite(radius))
    return 0.f;
  if (radius * 2.f > w)
    radius = w * 0.5f;
  if (radius * 2.f > h)
    radius = h * 0.5f;
  return radius;
}

static float sw_rrect_sdf(float px, float py, float x, float y, float w, float h,
                          float radius) {
  float cx = x + w * 0.5f;
  float cy = y + h * 0.5f;
  float hw = w * 0.5f;
  float hh = h * 0.5f;
  float r = sw_clamp_radius(radius, w, h);
  float qx = fabsf(px - cx) - (hw - r);
  float qy = fabsf(py - cy) - (hh - r);
  float ox = qx > 0.f ? qx : 0.f;
  float oy = qy > 0.f ? qy : 0.f;
  float inside = qx > qy ? qx : qy;
  if (inside > 0.f)
    inside = 0.f;
  return inside + sqrtf(ox * ox + oy * oy) - r;
}

static float sw_coverage_from_sdf(float sdf) {
  float cov = 0.5f - sdf;
  if (cov <= 0.f)
    return 0.f;
  if (cov >= 1.f)
    return 1.f;
  return cov;
}

static float sw_rrclip_coverage(const SkCanvas *canvas, double px, double py) {
  float cov = 1.f;
  int i;
  if (!canvas || canvas->rrclip_n <= 0)
    return 1.f;
  for (i = 0; i < canvas->rrclip_n; i++) {
    const SwRRectClip *rc = &canvas->rrclips[i];
    double ux = px - rc->tx;
    double uy = py - rc->ty;
    double lx = rc->inv_a * ux + rc->inv_b * uy;
    double ly = -rc->inv_b * ux + rc->inv_a * uy;
    float sdf;
    /* Axis-aligned clips skip the SDF in the interior and far outside. */
    if (rc->inv_b == 0. && rc->inv_a > 0. && rc->scale > 0.) {
      float pad = 1.f / (float)rc->scale;
      float x0 = rc->x, y0 = rc->y, x1 = rc->x + rc->w, y1 = rc->y + rc->h;
      float r = rc->radius;
      if ((float)lx < x0 - pad || (float)lx > x1 + pad || (float)ly < y0 - pad ||
          (float)ly > y1 + pad)
        return 0.f;
      if (((float)lx > x0 + r && (float)lx < x1 - r && (float)ly > y0 + pad &&
           (float)ly < y1 - pad) ||
          ((float)ly > y0 + r && (float)ly < y1 - r && (float)lx > x0 + pad &&
           (float)lx < x1 - pad))
        continue;
    }
    sdf = sw_rrect_sdf((float)lx, (float)ly, rc->x, rc->y, rc->w, rc->h,
                       rc->radius);
    cov *= sw_coverage_from_sdf((float)(sdf * rc->scale));
    if (!(cov > 0.f))
      return 0.f;
  }
  return cov;
}

static void sw_box_blur_h(const float *src, float *dst, int bw, int bh, int rad) {
  int iy, ix;
  for (iy = 0; iy < bh; iy++) {
    const float *row = src + iy * bw;
    float *out = dst + iy * bw;
    float sum = 0.f;
    int n = 0;
    int right = rad < bw ? rad : bw - 1;
    for (ix = 0; ix <= right; ix++) {
      sum += row[ix];
      n++;
    }
    out[0] = n ? sum / (float)n : 0.f;
    for (ix = 1; ix < bw; ix++) {
      int add = ix + rad;
      int rem = ix - rad - 1;
      if (add < bw) {
        sum += row[add];
        n++;
      }
      if (rem >= 0) {
        sum -= row[rem];
        n--;
      }
      out[ix] = n ? sum / (float)n : 0.f;
    }
  }
}

static void sw_box_blur_v(const float *src, float *dst, int bw, int bh, int rad) {
  int ix, iy;
  for (ix = 0; ix < bw; ix++) {
    float sum = 0.f;
    int n = 0;
    int bottom = rad < bh ? rad : bh - 1;
    for (iy = 0; iy <= bottom; iy++) {
      sum += src[iy * bw + ix];
      n++;
    }
    dst[ix] = n ? sum / (float)n : 0.f;
    for (iy = 1; iy < bh; iy++) {
      int add = iy + rad;
      int rem = iy - rad - 1;
      if (add < bh) {
        sum += src[add * bw + ix];
        n++;
      }
      if (rem >= 0) {
        sum -= src[rem * bw + ix];
        n--;
      }
      dst[iy * bw + ix] = n ? sum / (float)n : 0.f;
    }
  }
}

static void sw_emit_cov(SkCanvas *canvas, int x, int y, SkColor color, float cov) {
  if (!canvas || !canvas->surface || !(cov > 0.f) || color.a == 0)
    return;
  if (cov < 1.f)
    color.a = (uint8_t)(color.a * cov + 0.5f);
  if (color.a == 0)
    return;
  if (canvas->surface->gpu) {
    float rcov = sw_rrclip_coverage(canvas, x + .5, y + .5);
    if (!(rcov > 0.f))
      return;
    if (rcov < 1.f)
      color.a = (uint8_t)(color.a * rcov + 0.5f);
    if (color.a)
      sk_gpu_fill_rect(canvas->surface->target, x, y, x + 1, y + 1,
                       canvas->clip_x0, canvas->clip_y0, canvas->clip_x1,
                       canvas->clip_y1, color.r, color.g, color.b, color.a);
    return;
  }
  put_pixel(canvas->surface, x, y, color);
}

static int sw_geom_bounds(SkCanvas *canvas, float x, float y, float w, float h,
                          float pad, int *x0, int *y0, int *x1, int *y1) {
  double min_x, min_y, max_x, max_y, det;
  int sx0, sy0, sx1, sy1;
  if (!canvas || !canvas->surface)
    return 0;
  det = sw_det(canvas);
  if (!(det > 0.) || !isfinite(det) || !(w > 0.f) || !(h > 0.f))
    return 0;
  sw_quad_bounds(canvas, x - pad, y - pad, w + 2.f * pad, h + 2.f * pad, &min_x,
                 &min_y, &max_x, &max_y);
  *x0 = sw_floor_int(min_x);
  *y0 = sw_floor_int(min_y);
  *x1 = sw_ceil_int(max_x);
  *y1 = sw_ceil_int(max_y);
  sx0 = canvas->clip_x0 > 0 ? canvas->clip_x0 : 0;
  sy0 = canvas->clip_y0 > 0 ? canvas->clip_y0 : 0;
  sx1 = canvas->clip_x1 < canvas->surface->width ? canvas->clip_x1
                                                 : canvas->surface->width;
  sy1 = canvas->clip_y1 < canvas->surface->height ? canvas->clip_y1
                                                  : canvas->surface->height;
  if (*x0 < sx0)
    *x0 = sx0;
  if (*y0 < sy0)
    *y0 = sy0;
  if (*x1 > sx1)
    *x1 = sx1;
  if (*y1 > sy1)
    *y1 = sy1;
  return *x0 < *x1 && *y0 < *y1;
}

static void sw_device_to_local(const SkCanvas *canvas, double px, double py,
                               double *lx, double *ly) {
  double det = sw_det(canvas);
  double ux = px - canvas->tx;
  double uy = py - canvas->ty;
  *lx = (canvas->a * ux + canvas->b * uy) / det;
  *ly = (-canvas->b * ux + canvas->a * uy) / det;
}

void sk_canvas_draw_rrect(SkCanvas *canvas, float x, float y, float w, float h,
                          float radius, const SkPaint *paint) {
  int x0, y0, x1, y1, ix, iy;
  float scale;
  if (!paint)
    return;
  if (!(radius >= 0.5f)) {
    sk_canvas_draw_rect(canvas, x, y, w, h, paint);
    return;
  }
  if (!sw_geom_bounds(canvas, x, y, w, h, 1.f, &x0, &y0, &x1, &y1))
    return;
  if (!canvas->surface->gpu)
    cpu_paint_ops++;
  scale = (float)sqrt(sw_det(canvas));
  for (iy = y0; iy < y1; iy++) {
    for (ix = x0; ix < x1; ix++) {
      double lx, ly;
      float sdf, cov, pad, r;
      sw_device_to_local(canvas, ix + .5, iy + .5, &lx, &ly);
      if (canvas->b == 0.f && canvas->a > 0.f && scale > 0.f) {
        pad = 1.f / scale;
        r = sw_clamp_radius(radius, w, h);
        if ((float)lx < x - pad || (float)lx > x + w + pad || (float)ly < y - pad ||
            (float)ly > y + h + pad)
          continue;
        if (((float)lx > x + r && (float)lx < x + w - r && (float)ly > y + pad &&
             (float)ly < y + h - pad) ||
            ((float)ly > y + r && (float)ly < y + h - r && (float)lx > x + pad &&
             (float)lx < x + w - pad)) {
          sw_emit_cov(canvas, ix, iy, paint->color, 1.f);
          continue;
        }
      }
      sdf = sw_rrect_sdf((float)lx, (float)ly, x, y, w, h, radius);
      cov = sw_coverage_from_sdf(sdf * scale);
      sw_emit_cov(canvas, ix, iy, paint->color, cov);
    }
  }
}

void sk_canvas_stroke_rrect(SkCanvas *canvas, float x, float y, float w, float h,
                            float radius, float stroke, const SkPaint *paint) {
  int x0, y0, x1, y1, ix, iy;
  float scale, inner_r;
  if (!paint || !(stroke > 0.f) || !isfinite(stroke))
    return;
  if (stroke * 2.f >= w || stroke * 2.f >= h) {
    sk_canvas_draw_rrect(canvas, x, y, w, h, radius, paint);
    return;
  }
  if (!sw_geom_bounds(canvas, x, y, w, h, 1.f, &x0, &y0, &x1, &y1))
    return;
  if (!canvas->surface->gpu)
    cpu_paint_ops++;
  scale = (float)sqrt(sw_det(canvas));
  inner_r = sw_clamp_radius(radius, w, h) - stroke;
  if (inner_r < 0.f)
    inner_r = 0.f;
  for (iy = y0; iy < y1; iy++) {
    for (ix = x0; ix < x1; ix++) {
      double lx, ly;
      float outer, inner, cov, pad;
      sw_device_to_local(canvas, ix + .5, iy + .5, &lx, &ly);
      if (canvas->b == 0.f && canvas->a > 0.f && scale > 0.f) {
        pad = 1.f / scale;
        if ((float)lx < x - pad || (float)lx > x + w + pad || (float)ly < y - pad ||
            (float)ly > y + h + pad)
          continue;
        if ((float)lx > x + stroke + pad && (float)lx < x + w - stroke - pad &&
            (float)ly > y + stroke + pad && (float)ly < y + h - stroke - pad &&
            (((float)lx > x + stroke + inner_r &&
              (float)lx < x + w - stroke - inner_r) ||
             ((float)ly > y + stroke + inner_r &&
              (float)ly < y + h - stroke - inner_r)))
          continue;
      }
      outer = sw_rrect_sdf((float)lx, (float)ly, x, y, w, h, radius);
      inner = sw_rrect_sdf((float)lx, (float)ly, x + stroke, y + stroke,
                           w - 2.f * stroke, h - 2.f * stroke, inner_r);
      cov = sw_coverage_from_sdf(outer * scale) *
            (1.f - sw_coverage_from_sdf(inner * scale));
      sw_emit_cov(canvas, ix, iy, paint->color, cov);
    }
  }
}

typedef struct SwShadowMask {
  float w, h, radius, dx, dy, blur, scale, frac_x, frac_y;
  int bw, bh, origin_x, origin_y;
  float *cov;
  struct SwShadowMask *next;
} SwShadowMask;

static SwShadowMask *sw_shadow_masks;
static int sw_shadow_mask_n;

static void sw_shadow_mask_clear(void) {
  while (sw_shadow_masks) {
    SwShadowMask *next = sw_shadow_masks->next;
    free(sw_shadow_masks->cov);
    free(sw_shadow_masks);
    sw_shadow_masks = next;
  }
  sw_shadow_mask_n = 0;
}

static SwShadowMask *sw_shadow_mask_find(float w, float h, float radius, float dx,
                                         float dy, float blur, float scale,
                                         float frac_x, float frac_y) {
  SwShadowMask *mask;
  for (mask = sw_shadow_masks; mask; mask = mask->next) {
    if (mask->w == w && mask->h == h && mask->radius == radius && mask->dx == dx &&
        mask->dy == dy && mask->blur == blur && mask->scale == scale &&
        mask->frac_x == frac_x && mask->frac_y == frac_y)
      return mask;
  }
  return NULL;
}

static SwShadowMask *sw_shadow_mask_build(float frac_x, float frac_y, float w,
                                          float h, float radius, float dx,
                                          float dy, float blur, float scale,
                                          int rad) {
  SwShadowMask *entry;
  float *tmp;
  int ix, iy, pass, bw, bh, x0, y0, x1, y1;
  float pad = (float)rad + 1.f;
  float x = frac_x / scale;
  float y = frac_y / scale;
  double min_x = (double)scale * (double)(x + dx - pad);
  double min_y = (double)scale * (double)(y + dy - pad);
  double max_x = (double)scale * (double)(x + dx + w + pad);
  double max_y = (double)scale * (double)(y + dy + h + pad);
  x0 = sw_floor_int(min_x);
  y0 = sw_floor_int(min_y);
  x1 = sw_ceil_int(max_x);
  y1 = sw_ceil_int(max_y);
  bw = x1 - x0;
  bh = y1 - y0;
  if (bw < 1 || bh < 1)
    return NULL;
  if (sw_shadow_mask_n >= 16)
    sw_shadow_mask_clear();
  entry = (SwShadowMask *)calloc(1, sizeof *entry);
  tmp = (float *)calloc((size_t)bw * (size_t)bh, sizeof(float));
  if (!entry || !tmp) {
    free(entry);
    free(tmp);
    return NULL;
  }
  entry->cov = (float *)calloc((size_t)bw * (size_t)bh, sizeof(float));
  if (!entry->cov) {
    free(tmp);
    free(entry);
    return NULL;
  }
  for (iy = 0; iy < bh; iy++) {
    for (ix = 0; ix < bw; ix++) {
      double lx = ((double)(x0 + ix) + .5) / (double)scale;
      double ly = ((double)(y0 + iy) + .5) / (double)scale;
      float sdf = sw_rrect_sdf((float)lx - dx, (float)ly - dy, x, y, w, h, radius);
      entry->cov[iy * bw + ix] = sw_coverage_from_sdf(sdf * scale);
    }
  }
  for (pass = 0; pass < 3 && rad > 0; pass++) {
    sw_box_blur_h(entry->cov, tmp, bw, bh, rad);
    sw_box_blur_v(tmp, entry->cov, bw, bh, rad);
  }
  free(tmp);
  entry->w = w;
  entry->h = h;
  entry->radius = radius;
  entry->dx = dx;
  entry->dy = dy;
  entry->blur = blur;
  entry->scale = scale;
  entry->frac_x = frac_x;
  entry->frac_y = frac_y;
  entry->bw = bw;
  entry->bh = bh;
  entry->origin_x = x0;
  entry->origin_y = y0;
  entry->next = sw_shadow_masks;
  sw_shadow_masks = entry;
  sw_shadow_mask_n++;
  return entry;
}

void sk_canvas_draw_rrect_shadow(SkCanvas *canvas, float x, float y, float w,
                                 float h, float radius, float dx, float dy,
                                 float blur, SkColor color) {
  int x0, y0, x1, y1, ix, iy, bw, bh, pass, rad;
  float *mask, *tmp;
  if (color.a == 0)
    return;
  if (!(blur > 0.f) || !isfinite(blur))
    blur = 0.f;
  rad = (int)(blur + 0.5f);
  if (rad < 0)
    rad = 0;
  if (rad > 32)
    rad = 32;
  /* Reuse a blurred mask when the canvas is an untranslated scale. */
  if (canvas && canvas->surface && canvas->b == 0.f && canvas->a > 0.f &&
      canvas->tx == 0.f && canvas->ty == 0.f) {
    float scale = canvas->a;
    double dev_x = (double)scale * (double)x;
    double dev_y = (double)scale * (double)y;
    int base_x = sw_floor_int(dev_x);
    int base_y = sw_floor_int(dev_y);
    float frac_x = (float)(dev_x - (double)base_x);
    float frac_y = (float)(dev_y - (double)base_y);
    SwShadowMask *cached;
    if (!sw_geom_bounds(canvas, x + dx, y + dy, w, h, (float)rad + 1.f, &x0, &y0,
                        &x1, &y1))
      return;
    if (!canvas->surface->gpu)
      cpu_paint_ops++;
    cached = sw_shadow_mask_find(w, h, radius, dx, dy, blur, scale, frac_x, frac_y);
    if (!cached)
      cached = sw_shadow_mask_build(frac_x, frac_y, w, h, radius, dx, dy, blur,
                                    scale, rad);
    if (cached) {
      int ox = base_x + cached->origin_x;
      int oy = base_y + cached->origin_y;
      int fast = canvas->rclip_n == 0 && canvas->rrclip_n == 0 &&
                 !canvas->surface->gpu;
      for (iy = 0; iy < cached->bh; iy++) {
        int py = oy + iy;
        if (py < canvas->clip_y0 || py >= canvas->clip_y1 || py < 0 ||
            py >= canvas->surface->height)
          continue;
        for (ix = 0; ix < cached->bw; ix++) {
          float cov = cached->cov[iy * cached->bw + ix];
          int px = ox + ix;
          SkColor ink = color;
          if (!(cov > 0.f) || px < canvas->clip_x0 || px >= canvas->clip_x1 ||
              px < 0 || px >= canvas->surface->width)
            continue;
          if (fast) {
            uint8_t *p;
            uint8_t ia;
            if (cov < 1.f)
              ink.a = (uint8_t)(ink.a * cov + 0.5f);
            if (ink.a == 0)
              continue;
            p = canvas->surface->pixels +
                ((size_t)py * (size_t)canvas->surface->width + (size_t)px) * 4;
            if (ink.a == 255) {
              p[0] = ink.r;
              p[1] = ink.g;
              p[2] = ink.b;
              p[3] = 255;
            } else {
              ia = (uint8_t)(255 - ink.a);
              p[0] = (uint8_t)((ink.r * ink.a + p[0] * ia) / 255);
              p[1] = (uint8_t)((ink.g * ink.a + p[1] * ia) / 255);
              p[2] = (uint8_t)((ink.b * ink.a + p[2] * ia) / 255);
              p[3] = (uint8_t)(ink.a + (p[3] * ia) / 255);
            }
          } else {
            sw_emit_cov(canvas, px, py, color, cov);
          }
        }
      }
      return;
    }
  }
  if (!sw_geom_bounds(canvas, x + dx, y + dy, w, h, (float)rad + 1.f, &x0, &y0,
                      &x1, &y1))
    return;
  bw = x1 - x0;
  bh = y1 - y0;
  mask = (float *)calloc((size_t)bw * (size_t)bh, sizeof(float));
  tmp = (float *)calloc((size_t)bw * (size_t)bh, sizeof(float));
  if (!mask || !tmp) {
    free(mask);
    free(tmp);
    return;
  }
  if (!canvas->surface->gpu)
    cpu_paint_ops++;
  {
    float scale = (float)sqrt(sw_det(canvas));
    for (iy = 0; iy < bh; iy++) {
      for (ix = 0; ix < bw; ix++) {
        double lx, ly;
        float sdf;
        sw_device_to_local(canvas, x0 + ix + .5, y0 + iy + .5, &lx, &ly);
        sdf = sw_rrect_sdf((float)lx - dx, (float)ly - dy, x, y, w, h, radius);
        mask[iy * bw + ix] = sw_coverage_from_sdf(sdf * scale);
      }
    }
  }
  for (pass = 0; pass < 3 && rad > 0; pass++) {
    sw_box_blur_h(mask, tmp, bw, bh, rad);
    sw_box_blur_v(tmp, mask, bw, bh, rad);
  }
  for (iy = 0; iy < bh; iy++) {
    for (ix = 0; ix < bw; ix++)
      sw_emit_cov(canvas, x0 + ix, y0 + iy, color, mask[iy * bw + ix]);
  }
  free(mask);
  free(tmp);
}

static uint8_t sw_lerp_u8(uint8_t a, uint8_t b, float t) {
  return (uint8_t)(a + (b - a) * t + 0.5f);
}

void sk_canvas_draw_rrect_linear(SkCanvas *canvas, float x, float y, float w,
                                 float h, float radius, float x0, float y0,
                                 float x1, float y1, SkColor c0, SkColor c1) {
  int ix0, iy0, ix1, iy1, ix, iy;
  float scale, ax, ay, alen2;
  if (!sw_geom_bounds(canvas, x, y, w, h, 1.f, &ix0, &iy0, &ix1, &iy1))
    return;
  if (!canvas->surface->gpu)
    cpu_paint_ops++;
  scale = (float)sqrt(sw_det(canvas));
  ax = x1 - x0;
  ay = y1 - y0;
  alen2 = ax * ax + ay * ay;
  for (iy = iy0; iy < iy1; iy++) {
    for (ix = ix0; ix < ix1; ix++) {
      double lx, ly;
      float sdf, cov, t;
      SkColor color;
      sw_device_to_local(canvas, ix + .5, iy + .5, &lx, &ly);
      if (radius >= 0.5f && canvas->b == 0.f && canvas->a > 0.f && scale > 0.f) {
        float pad = 1.f / scale;
        float r = sw_clamp_radius(radius, w, h);
        if ((float)lx < x - pad || (float)lx > x + w + pad || (float)ly < y - pad ||
            (float)ly > y + h + pad)
          continue;
        if (((float)lx > x + r && (float)lx < x + w - r && (float)ly > y + pad &&
             (float)ly < y + h - pad) ||
            ((float)ly > y + r && (float)ly < y + h - r && (float)lx > x + pad &&
             (float)lx < x + w - pad))
          sdf = -1.f;
        else
          sdf = sw_rrect_sdf((float)lx, (float)ly, x, y, w, h, radius);
      } else {
        sdf = sw_rrect_sdf((float)lx, (float)ly, x, y, w, h, radius);
      }
      cov = radius >= 0.5f ? sw_coverage_from_sdf(sdf * scale)
                           : (((float)lx >= x && (float)lx < x + w &&
                               (float)ly >= y && (float)ly < y + h)
                                  ? 1.f
                                  : 0.f);
      if (!(cov > 0.f))
        continue;
      if (alen2 > 0.f)
        t = (((float)lx - x0) * ax + ((float)ly - y0) * ay) / alen2;
      else
        t = 1.f;
      if (t < 0.f)
        t = 0.f;
      if (t > 1.f)
        t = 1.f;
      color.r = sw_lerp_u8(c0.r, c1.r, t);
      color.g = sw_lerp_u8(c0.g, c1.g, t);
      color.b = sw_lerp_u8(c0.b, c1.b, t);
      color.a = sw_lerp_u8(c0.a, c1.a, t);
      sw_emit_cov(canvas, ix, iy, color, cov);
    }
  }
}

enum { SW_PATH_MOVE = 1, SW_PATH_LINE, SW_PATH_QUAD, SW_PATH_CUBIC, SW_PATH_CLOSE };

typedef struct {
  int verb;
  float x, y, cx, cy, c2x, c2y;
} SwPathVerb;

struct SkPath {
  SwPathVerb *verbs;
  int n;
  int cap;
  float cx, cy;
  int has;
};

static int sw_path_push(SkPath *path, SwPathVerb verb) {
  if (!path)
    return 0;
  if (path->n >= path->cap) {
    int cap = path->cap ? path->cap * 2 : 16;
    SwPathVerb *grown = realloc(path->verbs, (size_t)cap * sizeof *grown);
    if (!grown)
      return 0;
    path->verbs = grown;
    path->cap = cap;
  }
  path->verbs[path->n++] = verb;
  return 1;
}

SkPath *sk_path_new(void) { return (SkPath *)calloc(1, sizeof(SkPath)); }

void sk_path_delete(SkPath *path) {
  if (!path)
    return;
  free(path->verbs);
  free(path);
}

void sk_path_move_to(SkPath *path, float x, float y) {
  if (!path)
    return;
  sw_path_push(path, (SwPathVerb){.verb = SW_PATH_MOVE, .x = x, .y = y});
  path->cx = x;
  path->cy = y;
  path->has = 1;
}

void sk_path_line_to(SkPath *path, float x, float y) {
  if (!path)
    return;
  if (!path->has)
    sk_path_move_to(path, 0.f, 0.f);
  sw_path_push(path, (SwPathVerb){.verb = SW_PATH_LINE, .x = x, .y = y});
  path->cx = x;
  path->cy = y;
}

void sk_path_quad_to(SkPath *path, float cx, float cy, float x, float y) {
  if (!path)
    return;
  if (!path->has)
    sk_path_move_to(path, 0.f, 0.f);
  sw_path_push(path,
               (SwPathVerb){.verb = SW_PATH_QUAD, .cx = cx, .cy = cy, .x = x, .y = y});
  path->cx = x;
  path->cy = y;
}

void sk_path_cubic_to(SkPath *path, float c1x, float c1y, float c2x, float c2y,
                      float x, float y) {
  if (!path)
    return;
  if (!path->has)
    sk_path_move_to(path, 0.f, 0.f);
  sw_path_push(path, (SwPathVerb){.verb = SW_PATH_CUBIC,
                                  .cx = c1x,
                                  .cy = c1y,
                                  .c2x = c2x,
                                  .c2y = c2y,
                                  .x = x,
                                  .y = y});
  path->cx = x;
  path->cy = y;
}

void sk_path_close(SkPath *path) {
  if (!path)
    return;
  sw_path_push(path, (SwPathVerb){.verb = SW_PATH_CLOSE});
}

typedef struct {
  float *xy;
  int n;
  int cap;
} SwPoly;

static int sw_poly_add(SwPoly *poly, float x, float y) {
  if (poly->n >= poly->cap) {
    int cap = poly->cap ? poly->cap * 2 : 32;
    float *grown = realloc(poly->xy, (size_t)cap * 2u * sizeof(float));
    if (!grown)
      return 0;
    poly->xy = grown;
    poly->cap = cap;
  }
  poly->xy[poly->n * 2] = x;
  poly->xy[poly->n * 2 + 1] = y;
  poly->n++;
  return 1;
}

static void sw_flatten_quad(SwPoly *poly, float x0, float y0, float cx, float cy,
                            float x1, float y1, int depth) {
  float mx = (x0 + 2.f * cx + x1) * 0.25f;
  float my = (y0 + 2.f * cy + y1) * 0.25f;
  float dx = x1 - x0, dy = y1 - y0;
  float d = fabsf((cx - x1) * dy - (cy - y1) * dx) +
            fabsf((cx - x0) * dy - (cy - y0) * dx);
  if (depth >= 6 || d <= 0.25f * (fabsf(dx) + fabsf(dy) + 1.f)) {
    sw_poly_add(poly, x1, y1);
    return;
  }
  sw_flatten_quad(poly, x0, y0, (x0 + cx) * 0.5f, (y0 + cy) * 0.5f, mx, my,
                  depth + 1);
  sw_flatten_quad(poly, mx, my, (cx + x1) * 0.5f, (cy + y1) * 0.5f, x1, y1,
                  depth + 1);
}

static void sw_flatten_cubic(SwPoly *poly, float x0, float y0, float c1x,
                             float c1y, float c2x, float c2y, float x1, float y1,
                             int depth) {
  float x01 = (x0 + c1x) * 0.5f, y01 = (y0 + c1y) * 0.5f;
  float x12 = (c1x + c2x) * 0.5f, y12 = (c1y + c2y) * 0.5f;
  float x23 = (c2x + x1) * 0.5f, y23 = (c2y + y1) * 0.5f;
  float x012 = (x01 + x12) * 0.5f, y012 = (y01 + y12) * 0.5f;
  float x123 = (x12 + x23) * 0.5f, y123 = (y12 + y23) * 0.5f;
  float mx = (x012 + x123) * 0.5f, my = (y012 + y123) * 0.5f;
  if (depth >= 6) {
    sw_poly_add(poly, x1, y1);
    return;
  }
  sw_flatten_cubic(poly, x0, y0, x01, y01, x012, y012, mx, my, depth + 1);
  sw_flatten_cubic(poly, mx, my, x123, y123, x23, y23, x1, y1, depth + 1);
}

static int sw_flatten_path(const SkPath *path, SwPoly *poly, float *minx,
                           float *miny, float *maxx, float *maxy) {
  int i;
  float cx = 0.f, cy = 0.f, sx = 0.f, sy = 0.f;
  int has = 0;
  if (!path || path->n <= 0)
    return 0;
  for (i = 0; i < path->n; i++) {
    const SwPathVerb *v = &path->verbs[i];
    if (v->verb == SW_PATH_MOVE) {
      cx = sx = v->x;
      cy = sy = v->y;
      sw_poly_add(poly, cx, cy);
      has = 1;
    } else if (v->verb == SW_PATH_LINE) {
      if (!has) {
        cx = sx = 0.f;
        cy = sy = 0.f;
        sw_poly_add(poly, cx, cy);
        has = 1;
      }
      sw_poly_add(poly, v->x, v->y);
      cx = v->x;
      cy = v->y;
    } else if (v->verb == SW_PATH_QUAD) {
      sw_flatten_quad(poly, cx, cy, v->cx, v->cy, v->x, v->y, 0);
      cx = v->x;
      cy = v->y;
    } else if (v->verb == SW_PATH_CUBIC) {
      sw_flatten_cubic(poly, cx, cy, v->cx, v->cy, v->c2x, v->c2y, v->x, v->y, 0);
      cx = v->x;
      cy = v->y;
    } else if (v->verb == SW_PATH_CLOSE) {
      sw_poly_add(poly, sx, sy);
      cx = sx;
      cy = sy;
    }
  }
  if (poly->n < 2)
    return 0;
  *minx = *maxx = poly->xy[0];
  *miny = *maxy = poly->xy[1];
  for (i = 1; i < poly->n; i++) {
    float px = poly->xy[i * 2], py = poly->xy[i * 2 + 1];
    if (px < *minx)
      *minx = px;
    if (py < *miny)
      *miny = py;
    if (px > *maxx)
      *maxx = px;
    if (py > *maxy)
      *maxy = py;
  }
  return 1;
}

static int sw_point_in_poly(const SwPoly *poly, float x, float y) {
  int i, wn = 0;
  for (i = 0; i < poly->n - 1; i++) {
    float x0 = poly->xy[i * 2], y0 = poly->xy[i * 2 + 1];
    float x1 = poly->xy[i * 2 + 2], y1 = poly->xy[i * 2 + 3];
    if (y0 <= y) {
      if (y1 > y && (x1 - x0) * (y - y0) - (x - x0) * (y1 - y0) > 0.f)
        wn++;
    } else if (y1 <= y && (x1 - x0) * (y - y0) - (x - x0) * (y1 - y0) < 0.f) {
      wn--;
    }
  }
  return wn != 0;
}

static float sw_dist_seg(float px, float py, float x0, float y0, float x1,
                         float y1) {
  float dx = x1 - x0, dy = y1 - y0;
  float len2 = dx * dx + dy * dy;
  float t, qx, qy;
  if (!(len2 > 0.f)) {
    dx = px - x0;
    dy = py - y0;
    return sqrtf(dx * dx + dy * dy);
  }
  t = ((px - x0) * dx + (py - y0) * dy) / len2;
  if (t < 0.f)
    t = 0.f;
  if (t > 1.f)
    t = 1.f;
  qx = x0 + t * dx;
  qy = y0 + t * dy;
  dx = px - qx;
  dy = py - qy;
  return sqrtf(dx * dx + dy * dy);
}

void sk_canvas_draw_path(SkCanvas *canvas, const SkPath *path,
                         const SkPaint *paint) {
  SwPoly poly = {0};
  float minx, miny, maxx, maxy, scale;
  int x0, y0, x1, y1, ix, iy, sx, sy;
  if (!canvas || !paint)
    return;
  if (!sw_flatten_path(path, &poly, &minx, &miny, &maxx, &maxy)) {
    free(poly.xy);
    return;
  }
  if (!sw_geom_bounds(canvas, minx, miny, maxx - minx, maxy - miny, 1.f, &x0, &y0,
                      &x1, &y1)) {
    free(poly.xy);
    return;
  }
  if (!canvas->surface->gpu)
    cpu_paint_ops++;
  scale = (float)sqrt(sw_det(canvas));
  for (iy = y0; iy < y1; iy++) {
    for (ix = x0; ix < x1; ix++) {
      int hits = 0;
      for (sy = 0; sy < 4; sy++) {
        for (sx = 0; sx < 4; sx++) {
          double lx, ly;
          sw_device_to_local(canvas, ix + (sx + 0.5) / 4.0, iy + (sy + 0.5) / 4.0,
                             &lx, &ly);
          if (sw_point_in_poly(&poly, (float)lx, (float)ly))
            hits++;
        }
      }
      sw_emit_cov(canvas, ix, iy, paint->color, hits / 16.f);
    }
  }
  (void)scale;
  free(poly.xy);
}

void sk_canvas_stroke_path(SkCanvas *canvas, const SkPath *path, float stroke,
                           const SkPaint *paint) {
  SwPoly poly = {0};
  float minx, miny, maxx, maxy, scale, half;
  int x0, y0, x1, y1, ix, iy, i;
  if (!canvas || !paint || !(stroke > 0.f))
    return;
  if (!sw_flatten_path(path, &poly, &minx, &miny, &maxx, &maxy)) {
    free(poly.xy);
    return;
  }
  half = stroke * 0.5f;
  if (!sw_geom_bounds(canvas, minx, miny, maxx - minx, maxy - miny, half + 1.f,
                      &x0, &y0, &x1, &y1)) {
    free(poly.xy);
    return;
  }
  if (!canvas->surface->gpu)
    cpu_paint_ops++;
  scale = (float)sqrt(sw_det(canvas));
  for (iy = y0; iy < y1; iy++) {
    for (ix = x0; ix < x1; ix++) {
      double lx, ly;
      float best = 1e9f, sdf, cov;
      sw_device_to_local(canvas, ix + .5, iy + .5, &lx, &ly);
      for (i = 0; i < poly.n - 1; i++) {
        float d = sw_dist_seg((float)lx, (float)ly, poly.xy[i * 2],
                              poly.xy[i * 2 + 1], poly.xy[i * 2 + 2],
                              poly.xy[i * 2 + 3]);
        if (d < best)
          best = d;
      }
      sdf = best - half;
      cov = sw_coverage_from_sdf(sdf * scale);
      sw_emit_cov(canvas, ix, iy, paint->color, cov);
    }
  }
  free(poly.xy);
}
