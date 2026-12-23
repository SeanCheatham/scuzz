/* Internal Skia-backed helpers for sk_capi (no sk_capi.h - avoids type
 * collisions). Declarations come from the shared header so the C bridge and
 * these definitions are checked against each other. */
#include "sk_capi_skia.h"

#include "include/core/SkCanvas.h"
#include "include/core/SkData.h"
#include "include/core/SkImage.h"
#include "include/core/SkSamplingOptions.h"
#include "include/core/SkFont.h"
#include "include/core/SkFontMgr.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkPaint.h"
#include "include/core/SkStream.h"
#include "include/core/SkSurface.h"
#include "include/core/SkTypeface.h"
#include "include/core/SkFontMetrics.h"
#include "include/core/SkFontArguments.h"
#include "include/core/SkRRect.h"
#include "include/core/SkPath.h"
#include "include/core/SkMaskFilter.h"
#include "include/core/SkBlurTypes.h"
#include <array>
#include <algorithm>
#include "include/encode/SkPngEncoder.h"
#include "include/ports/SkFontMgr_empty.h"

#include <hb.h>
#include <hb-ot.h>
#include "sk_text_shape.h"
#include <SheenBidi/SheenBidi.h>

#include <climits>
#include <cmath>
#include <memory>
#include <vector>
#include <cstdlib>
#include <cstring>
#include <mutex>

struct CapPaint {
  SkPaint paint;
  float text_size = 8.f;
};

struct CapCanvas {
  sk_sp<SkSurface> surface;
  SkCanvas *raw = nullptr;
};

struct CapSurface {
  sk_sp<SkSurface> surface;
  CapCanvas canvas;
};

extern "C" {
extern const unsigned char scuzz_font_latin[], scuzz_font_mono[];
extern const unsigned int scuzz_font_latin_len, scuzz_font_mono_len;
}

static float style_weight(int style) {
  if (style & 1) return 700.f;
  if (style & 32) return 600.f;
  if (style & 16) return 500.f;
  return 400.f;
}

static int weight_slot(int style) {
  if (style & 1) return 3;
  if (style & 32) return 2;
  if (style & 16) return 1;
  return 0;
}

static sk_sp<SkTypeface> clone_variations(const sk_sp<SkTypeface> &face, int index,
                                          float weight) {
  SkFontArguments::VariationPosition::Coordinate coordinates[2];
  int count = 0;
  coordinates[count++] = {SkSetFourByteTag('w', 'g', 'h', 't'), weight};
  if (!index)
    coordinates[count++] = {SkSetFourByteTag('o', 'p', 's', 'z'), 14.f};
  else if (index != 3)
    coordinates[count++] = {SkSetFourByteTag('w', 'd', 't', 'h'), 100.f};
  SkFontArguments arguments;
  arguments.setVariationDesignPosition({coordinates, count});
  auto cloned = face->makeClone(arguments);
  if (!cloned) std::abort();
  return cloned;
}

static sk_sp<SkTypeface> default_typeface() {
  static const auto face = [] {
    auto data = SkData::MakeWithoutCopy(scuzz_font_latin, scuzz_font_latin_len);
    auto manager = SkFontMgr_New_Custom_Empty();
    auto result = manager->makeFromData(data);
    if (!result) std::abort();
    return clone_variations(result, 0, 400.f);
  }();
  return face;
}

static sk_sp<SkTypeface> mono_typeface() {
  static const auto face = [] {
    auto data = SkData::MakeWithoutCopy(scuzz_font_mono, scuzz_font_mono_len);
    auto manager = SkFontMgr_New_Custom_Empty();
    auto result = manager->makeFromData(data);
    if (!result) std::abort();
    return result;
  }();
  return face;
}

static SkFont make_font(float size) {
  float px = size > 0.f ? size : 8.f;
  return SkFont(default_typeface(), px);
}

static SkFont make_mono_font(float size) {
  float px = size > 0.f ? size : 8.f;
  SkFont font(mono_typeface(), px);
  font.setSubpixel(true);
  font.setLinearMetrics(true);
  return font;
}

static hb_blob_t *font_table(hb_face_t *, hb_tag_t tag, void *data) {
  auto *typeface = static_cast<SkTypeface *>(data);
  sk_sp<SkData> table = typeface->copyTableData(tag);
  if (!table || table->size() > UINT_MAX) return hb_blob_get_empty();
  auto *bytes = static_cast<const char *>(table->data());
  unsigned length = static_cast<unsigned>(table->size());
  return hb_blob_create(bytes, length, HB_MEMORY_MODE_READONLY, table.release(),
    [](void *ptr) { static_cast<SkData *>(ptr)->unref(); });
}

extern "C" {
extern const unsigned char scuzz_font_devanagari[], scuzz_font_thai[], scuzz_font_sc[], scuzz_font_arabic[];
extern const unsigned int scuzz_font_devanagari_len, scuzz_font_thai_len, scuzz_font_sc_len, scuzz_font_arabic_len;
}

static sk_sp<SkTypeface> text_typeface(unsigned index, int style = 0) {
  static std::array<sk_sp<SkTypeface>, 20> faces;
  static std::array<std::once_flag, 20> once;
  unsigned slot = index * 4 + static_cast<unsigned>(weight_slot(style));
  std::call_once(once[slot], [index, style, slot] {
    if (!index) {
      faces[slot] = clone_variations(default_typeface(), 0, style_weight(style));
      return;
    }
    const unsigned char *data[] = {scuzz_font_devanagari, scuzz_font_thai, scuzz_font_sc, scuzz_font_arabic};
    const unsigned lengths[] = {scuzz_font_devanagari_len, scuzz_font_thai_len, scuzz_font_sc_len, scuzz_font_arabic_len};
    auto bytes = SkData::MakeWithoutCopy(data[index - 1], lengths[index - 1]);
    auto manager = SkFontMgr_New_Custom_Empty();
    auto face = manager->makeFromData(bytes);
    if (!face) std::abort();
    faces[slot] = clone_variations(face, static_cast<int>(index), style_weight(style));
  });
  return faces[slot];
}

static thread_local int g_shape_style = 0;

static hb_font_t *shape_font(unsigned index = 0) {
  using Font = std::unique_ptr<hb_font_t, decltype(&hb_font_destroy)>;
  static std::array<Font, 20> fonts = {
      Font(nullptr, hb_font_destroy), Font(nullptr, hb_font_destroy),
      Font(nullptr, hb_font_destroy), Font(nullptr, hb_font_destroy),
      Font(nullptr, hb_font_destroy), Font(nullptr, hb_font_destroy),
      Font(nullptr, hb_font_destroy), Font(nullptr, hb_font_destroy),
      Font(nullptr, hb_font_destroy), Font(nullptr, hb_font_destroy),
      Font(nullptr, hb_font_destroy), Font(nullptr, hb_font_destroy),
      Font(nullptr, hb_font_destroy), Font(nullptr, hb_font_destroy),
      Font(nullptr, hb_font_destroy), Font(nullptr, hb_font_destroy),
      Font(nullptr, hb_font_destroy), Font(nullptr, hb_font_destroy),
      Font(nullptr, hb_font_destroy), Font(nullptr, hb_font_destroy)};
  static std::array<std::once_flag, 20> once;
  unsigned slot = index * 4 + static_cast<unsigned>(weight_slot(g_shape_style));
  std::call_once(once[slot], [index, slot] {
    int style = static_cast<int>((slot % 4) == 3 ? 1 : (slot % 4) == 2 ? 32 : (slot % 4) == 1 ? 16 : 0);
    sk_sp<SkTypeface> typeface = text_typeface(index, style);
    if (!typeface) std::abort();
    typeface->ref();
    hb_face_t *face = hb_face_create_for_tables(font_table, typeface.get(),
      [](void *ptr) { static_cast<SkTypeface *>(ptr)->unref(); });
    hb_font_t *font = hb_font_create(face);
    hb_face_destroy(face);
    hb_ot_font_set_funcs(font);
    hb_variation_t variations[2];
    int count = 0;
    variations[count++] = {HB_TAG('w', 'g', 'h', 't'), style_weight(style)};
    if (!index) variations[count++] = {HB_TAG('o', 'p', 's', 'z'), 14.f};
    else if (index != 3) variations[count++] = {HB_TAG('w', 'd', 't', 'h'), 100.f};
    hb_font_set_variations(font, variations, count);
    hb_font_make_immutable(font);
    fonts[slot].reset(font);
  });
  return fonts[slot].get();
}

using scuzz_text::ShapedText;

static ShapedText shape_text(SkTextRange range, float size, int style = 0) {
  g_shape_style = style;
  return scuzz_text::shape_text(range, size, shape_font);
}

void scuzz_skia_font_text_positions(SkTextRange range, float font_px, int style,
                                    float *leading, float *trailing) {
  if (!leading || !trailing || !sk_text_valid(range) || range.bytes > INT_MAX) return;
  size_t bytes = range.end - range.start;
  const char *text = range.source ? range.source + range.start : nullptr;
  std::fill(leading, leading + bytes + 1, 0.f);
  std::fill(trailing, trailing + bytes + 1, 0.f);
  if (!text) return;
  if (style & 4) {
    SkFont font = make_mono_font(font_px);
    font.setEmbolden((style & 1) != 0);
    SBCodepointSequence sequence = {SBStringEncodingUTF8, const_cast<char *>(text), bytes};
    float x = 0.f;
    for (SBUInteger p = 0; p < bytes;) {
      SBUInteger start = p;
      SBCodepointSequenceGetCodepointAt(&sequence, &p);
      float next = x + font.measureText(text + start, p - start, SkTextEncoding::kUTF8);
      for (SBUInteger i = start; i < p; i++) { leading[i] = x; trailing[i] = next; }
      x = next;
    }
    leading[bytes] = trailing[bytes] = x;
    return;
  }
  g_shape_style = style;
  scuzz_text::text_positions(range, font_px, shape_font, leading, trailing);
}

void scuzz_skia_text_cluster_breaks(const char *text, size_t bytes, uint8_t *breaks) {
  g_shape_style = 0;
  scuzz_text::cluster_breaks(text, bytes, breaks, shape_font);
}

static float shaped_width(const char *text, size_t bytes, float size) {
  return shape_text(sk_text_range(text, bytes), size).width;
}

static void draw_shaped(CapCanvas *canvas, SkTextRange range,
                        float x, float y, const SkFont &font, const SkPaint &paint,
                        int style) {
  ShapedText shaped = shape_text(range, font.getSize(), style);
  std::vector<SkPoint> positions;
  positions.reserve(shaped.positions.size());
  for (const auto &point : shaped.positions) positions.push_back({point.x, point.y});
  for (size_t start = 0; start < shaped.glyphs.size();) {
    size_t end = start + 1;
    while (end < shaped.glyphs.size() && shaped.fonts[end] == shaped.fonts[start]) end++;
    SkFont selected = font;
    selected.setTypeface(text_typeface(shaped.fonts[start], style));
    canvas->raw->drawGlyphs(static_cast<int>(end - start), shaped.glyphs.data() + start,
      positions.data() + start, {x, y}, selected, paint);
    start = end;
  }
}

void *scuzz_skia_surface_make(int width, int height) {
  if (width <= 0 || height <= 0)
    return nullptr;
  sk_sp<SkSurface> surf = SkSurfaces::Raster(SkImageInfo::Make(
      width, height, kRGBA_8888_SkColorType, kPremul_SkAlphaType));
  if (!surf)
    return nullptr;
  auto *out = new CapSurface();
  out->surface = surf;
  out->canvas.surface = surf;
  out->canvas.raw = surf->getCanvas();
  return out;
}

void scuzz_skia_surface_unref(void *surface) {
  delete static_cast<CapSurface *>(surface);
}

void *scuzz_skia_surface_get_canvas(void *surface) {
  auto *s = static_cast<CapSurface *>(surface);
  return s ? &s->canvas : nullptr;
}

int scuzz_skia_surface_width(const void *surface) {
  auto *s = static_cast<const CapSurface *>(surface);
  return s && s->surface ? s->surface->width() : 0;
}

int scuzz_skia_surface_height(const void *surface) {
  auto *s = static_cast<const CapSurface *>(surface);
  return s && s->surface ? s->surface->height() : 0;
}

const uint8_t *scuzz_skia_surface_peek_pixels(const void *surface,
                                              size_t *out_size) {
  auto *s = static_cast<const CapSurface *>(surface);
  if (!s || !s->surface) {
    if (out_size)
      *out_size = 0;
    return nullptr;
  }
  SkPixmap pm;
  if (!s->surface->peekPixels(&pm)) {
    if (out_size)
      *out_size = 0;
    return nullptr;
  }
  if (out_size)
    *out_size = pm.computeByteSize();
  return static_cast<const uint8_t *>(pm.addr());
}

void scuzz_skia_canvas_clear(void *canvas, uint8_t r, uint8_t g, uint8_t b,
                             uint8_t a) {
  auto *c = static_cast<CapCanvas *>(canvas);
  if (!c || !c->raw)
    return;
  c->raw->clear(SkColor4f{r / 255.f, g / 255.f, b / 255.f, a / 255.f}.toSkColor());
}

void scuzz_skia_canvas_draw_rect(void *canvas, float x, float y, float w,
                                 float h, const void *paint) {
  auto *c = static_cast<CapCanvas *>(canvas);
  auto *p = static_cast<const CapPaint *>(paint);
  if (!c || !c->raw || !p || w <= 0 || h <= 0)
    return;
  c->raw->drawRect(SkRect::MakeXYWH(x, y, w, h), p->paint);
}

static float cap_clamp_radius(float radius, float w, float h) {
  if (!(radius > 0.f) || !std::isfinite(radius))
    return 0.f;
  if (radius * 2.f > w)
    radius = w * 0.5f;
  if (radius * 2.f > h)
    radius = h * 0.5f;
  return radius;
}

static SkRRect cap_rrect(float x, float y, float w, float h, float radius) {
  SkRRect rr;
  float r = cap_clamp_radius(radius, w, h);
  rr.setRectXY(SkRect::MakeXYWH(x, y, w, h), r, r);
  return rr;
}

void scuzz_skia_canvas_draw_rrect(void *canvas, float x, float y, float w,
                                  float h, float radius, const void *paint) {
  auto *c = static_cast<CapCanvas *>(canvas);
  auto *p = static_cast<const CapPaint *>(paint);
  if (!c || !c->raw || !p || !(w > 0.f) || !(h > 0.f))
    return;
  if (!(radius >= 0.5f)) {
    c->raw->drawRect(SkRect::MakeXYWH(x, y, w, h), p->paint);
    return;
  }
  c->raw->drawRRect(cap_rrect(x, y, w, h, radius), p->paint);
}

void scuzz_skia_canvas_stroke_rrect(void *canvas, float x, float y, float w,
                                    float h, float radius, float stroke,
                                    const void *paint) {
  auto *c = static_cast<CapCanvas *>(canvas);
  auto *p = static_cast<const CapPaint *>(paint);
  if (!c || !c->raw || !p || !(w > 0.f) || !(h > 0.f) || !(stroke > 0.f))
    return;
  if (stroke * 2.f >= w || stroke * 2.f >= h) {
    scuzz_skia_canvas_draw_rrect(canvas, x, y, w, h, radius, paint);
    return;
  }
  SkPaint stroke_paint = p->paint;
  stroke_paint.setStroke(true);
  stroke_paint.setStrokeWidth(stroke);
  float inset = stroke * 0.5f;
  float inner_r = cap_clamp_radius(radius, w, h) - inset;
  if (inner_r < 0.f)
    inner_r = 0.f;
  c->raw->drawRRect(cap_rrect(x + inset, y + inset, w - stroke, h - stroke, inner_r),
                    stroke_paint);
}

void scuzz_skia_canvas_draw_rrect_shadow(void *canvas, float x, float y, float w,
                                         float h, float radius, float dx,
                                         float dy, float blur, uint8_t r,
                                         uint8_t g, uint8_t b, uint8_t a) {
  auto *c = static_cast<CapCanvas *>(canvas);
  if (!c || !c->raw || !(w > 0.f) || !(h > 0.f) || a == 0)
    return;
  SkPaint paint;
  paint.setAntiAlias(true);
  paint.setColor4f(SkColor4f{r / 255.f, g / 255.f, b / 255.f, a / 255.f}, nullptr);
  if (blur > 0.f && std::isfinite(blur))
    paint.setMaskFilter(SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, blur * 0.5f, false));
  c->raw->save();
  c->raw->translate(dx, dy);
  c->raw->drawRRect(cap_rrect(x, y, w, h, radius), paint);
  c->raw->restore();
}

void scuzz_skia_canvas_draw_rrect_linear(void *canvas, float x, float y, float w,
                                         float h, float radius, float x0,
                                         float y0, float x1, float y1,
                                         uint8_t r0, uint8_t g0, uint8_t b0,
                                         uint8_t a0, uint8_t r1, uint8_t g1,
                                         uint8_t b1, uint8_t a1) {
  auto *c = static_cast<CapCanvas *>(canvas);
  if (!c || !c->raw || !(w > 0.f) || !(h > 0.f))
    return;
  /* The pin include tree has no skcms headers, so paint the gradient as
   * clipped strips. Later theme work can replace this with a shader. */
  float ax = x1 - x0;
  float ay = y1 - y0;
  float alen2 = ax * ax + ay * ay;
  int steps = 32;
  int i;
  c->raw->save();
  c->raw->clipRRect(cap_rrect(x, y, w, h, radius), SkClipOp::kIntersect, true);
  for (i = 0; i < steps; i++) {
    float t0 = (float)i / (float)steps;
    float t1 = (float)(i + 1) / (float)steps;
    float tm = (t0 + t1) * 0.5f;
    SkPaint paint;
    paint.setAntiAlias(false);
    paint.setColor4f(SkColor4f{(r0 + (r1 - r0) * tm) / 255.f,
                               (g0 + (g1 - g0) * tm) / 255.f,
                               (b0 + (b1 - b0) * tm) / 255.f,
                               (a0 + (a1 - a0) * tm) / 255.f},
                     nullptr);
    if (fabsf(ax) >= fabsf(ay) || !(alen2 > 0.f)) {
      float sx = x + w * t0;
      c->raw->drawRect(SkRect::MakeXYWH(sx, y, w * (t1 - t0) + 0.5f, h), paint);
    } else {
      float sy = y + h * t0;
      c->raw->drawRect(SkRect::MakeXYWH(x, sy, w, h * (t1 - t0) + 0.5f), paint);
    }
  }
  c->raw->restore();
}

void scuzz_skia_canvas_draw_string(void *canvas, const char *text, float x,
                                   float y, const void *paint) {
  auto *c = static_cast<CapCanvas *>(canvas);
  auto *p = static_cast<const CapPaint *>(paint);
  if (!c || !c->raw || !p || !text)
    return;
  SkFont font = make_font(p->text_size);
  draw_shaped(c, sk_text_range(text, std::strlen(text)), x, y, font, p->paint, 0);
}

void scuzz_skia_canvas_draw_string_mono(void *canvas, const char *text, float x,
                                        float y, const void *paint) {
  auto *c = static_cast<CapCanvas *>(canvas);
  auto *p = static_cast<const CapPaint *>(paint);
  if (!c || !c->raw || !p || !text)
    return;
  SkFont font = make_mono_font(p->text_size);
  c->raw->drawSimpleText(text, std::strlen(text), SkTextEncoding::kUTF8, x, y,
                         font, p->paint);
}

void scuzz_skia_canvas_save(void *canvas) {
  auto *c = static_cast<CapCanvas *>(canvas);
  if (c && c->raw)
    c->raw->save();
}

int scuzz_skia_canvas_save_layer_alpha(void *canvas, uint8_t alpha) {
  auto *c = static_cast<CapCanvas *>(canvas);
  if (!c || !c->raw) return 0;
  c->raw->saveLayerAlpha(nullptr, alpha);
  return 1;
}

void scuzz_skia_canvas_restore(void *canvas) {
  auto *c = static_cast<CapCanvas *>(canvas);
  if (c && c->raw)
    c->raw->restore();
}

int scuzz_skia_canvas_scale(void *canvas, float factor, float pivot_x, float pivot_y) {
  auto *c = static_cast<CapCanvas *>(canvas);
  if (!c || !c->raw || !(factor >= 0.f) || !std::isfinite(factor) ||
      !std::isfinite(pivot_x) || !std::isfinite(pivot_y)) return 0;
  SkMatrix local;
  local.setScale(factor, factor, pivot_x, pivot_y);
  SkMatrix matrix = c->raw->getTotalMatrix();
  matrix.preConcat(local);
  if (!local.isFinite() || !matrix.isFinite()) return 0;
  c->raw->setMatrix(matrix);
  return 1;
}

int scuzz_skia_canvas_rotate(void *canvas, float degrees, float pivot_x, float pivot_y) {
  auto *c = static_cast<CapCanvas *>(canvas);
  if (!c || !c->raw || !std::isfinite(degrees) ||
      !std::isfinite(pivot_x) || !std::isfinite(pivot_y)) return 0;
  float angle = std::fmod(degrees, 360.f);
  if (angle < 0.f) angle += 360.f;
  SkMatrix local;
  local.setRotate(angle, pivot_x, pivot_y);
  SkMatrix matrix = c->raw->getTotalMatrix();
  matrix.preConcat(local);
  if (!local.isFinite() || !matrix.isFinite()) return 0;
  c->raw->setMatrix(matrix);
  return 1;
}

void scuzz_skia_canvas_clip_rect(void *canvas, float x, float y, float w,
                                 float h) {
  auto *c = static_cast<CapCanvas *>(canvas);
  if (!c || !c->raw)
    return;
  if (w <= 0.f || h <= 0.f) {
    c->raw->clipRect(SkRect::MakeXYWH(0, 0, 0, 0), true);
    return;
  }
  c->raw->clipRect(SkRect::MakeXYWH(x, y, w, h), true);
}

void scuzz_skia_canvas_clip_rrect(void *canvas, float x, float y, float w,
                                  float h, float radius) {
  auto *c = static_cast<CapCanvas *>(canvas);
  if (!c || !c->raw)
    return;
  if (!(w > 0.f) || !(h > 0.f)) {
    c->raw->clipRect(SkRect::MakeXYWH(0, 0, 0, 0), true);
    return;
  }
  if (!(radius >= 0.5f)) {
    c->raw->clipRect(SkRect::MakeXYWH(x, y, w, h), true);
    return;
  }
  c->raw->clipRRect(cap_rrect(x, y, w, h, radius), SkClipOp::kIntersect, true);
}

void *scuzz_skia_path_new(void) { return new SkPath(); }

void scuzz_skia_path_delete(void *path) { delete static_cast<SkPath *>(path); }

void scuzz_skia_path_move_to(void *path, float x, float y) {
  auto *p = static_cast<SkPath *>(path);
  if (p)
    p->moveTo(x, y);
}

void scuzz_skia_path_line_to(void *path, float x, float y) {
  auto *p = static_cast<SkPath *>(path);
  if (p)
    p->lineTo(x, y);
}

void scuzz_skia_path_quad_to(void *path, float cx, float cy, float x, float y) {
  auto *p = static_cast<SkPath *>(path);
  if (p)
    p->quadTo(cx, cy, x, y);
}

void scuzz_skia_path_cubic_to(void *path, float c1x, float c1y, float c2x,
                              float c2y, float x, float y) {
  auto *p = static_cast<SkPath *>(path);
  if (p)
    p->cubicTo(c1x, c1y, c2x, c2y, x, y);
}

void scuzz_skia_path_close(void *path) {
  auto *p = static_cast<SkPath *>(path);
  if (p)
    p->close();
}

void scuzz_skia_canvas_draw_path(void *canvas, const void *path,
                                 const void *paint) {
  auto *c = static_cast<CapCanvas *>(canvas);
  auto *p = static_cast<const SkPath *>(path);
  auto *paint_in = static_cast<const CapPaint *>(paint);
  if (!c || !c->raw || !p || !paint_in)
    return;
  c->raw->drawPath(*p, paint_in->paint);
}

void scuzz_skia_canvas_stroke_path(void *canvas, const void *path, float stroke,
                                   const void *paint) {
  auto *c = static_cast<CapCanvas *>(canvas);
  auto *p = static_cast<const SkPath *>(path);
  auto *paint_in = static_cast<const CapPaint *>(paint);
  if (!c || !c->raw || !p || !paint_in || !(stroke > 0.f))
    return;
  SkPaint stroke_paint = paint_in->paint;
  stroke_paint.setStroke(true);
  stroke_paint.setStrokeWidth(stroke);
  stroke_paint.setStrokeCap(SkPaint::kRound_Cap);
  stroke_paint.setStrokeJoin(SkPaint::kRound_Join);
  c->raw->drawPath(*p, stroke_paint);
}

void *scuzz_skia_paint_new(void) {
  auto *p = new CapPaint();
  p->paint.setAntiAlias(true);
  p->paint.setColor(SK_ColorBLACK);
  return p;
}

void scuzz_skia_paint_delete(void *paint) {
  delete static_cast<CapPaint *>(paint);
}

void scuzz_skia_paint_set_color(void *paint, uint8_t r, uint8_t g, uint8_t b,
                                uint8_t a) {
  auto *p = static_cast<CapPaint *>(paint);
  if (!p)
    return;
  p->paint.setColor4f(SkColor4f{r / 255.f, g / 255.f, b / 255.f, a / 255.f},
                      nullptr);
}

void scuzz_skia_paint_set_text_size(void *paint, float size) {
  auto *p = static_cast<CapPaint *>(paint);
  if (p)
    p->text_size = size > 0.f ? size : 8.f;
}

float scuzz_skia_paint_get_text_size(const void *paint) {
  auto *p = static_cast<const CapPaint *>(paint);
  return p ? p->text_size : 8.f;
}

static SkFont styled_font(float size, int style) {
  SkFont font = (style & 4) ? make_mono_font(size)
                            : SkFont(text_typeface(0, style), size > 0.f ? size : 8.f);
  if (style & 4) font.setEmbolden((style & 1) != 0);
  if (style & 2) font.setSkewX(-0.2f);
  return font;
}

void scuzz_skia_font_metrics(float font_px, int style, float *ascent, float *descent) {
  SkFontMetrics metrics;
  styled_font(font_px, style).getMetrics(&metrics);
  if (ascent) *ascent = std::max(0.f, -metrics.fAscent);
  if (descent) *descent = std::max(0.f, metrics.fDescent);
}

void scuzz_skia_font_span_metrics(SkTextRange range, float font_px, int style,
                                 float *ascent, float *descent) {
  float a = 0.f, d = 0.f;
  if (style & 4) scuzz_skia_font_metrics(font_px, style, &a, &d);
  else {
    ShapedText shaped = shape_text(range, font_px, style);
    SkFont font = styled_font(font_px, style);
    for (size_t i = 0; i < shaped.glyphs.size(); i++) {
      font.setTypeface(text_typeface(shaped.fonts[i], style));
      SkRect bounds;
      font.getBounds(&shaped.glyphs[i], 1, &bounds, nullptr);
      a = std::max(a, -bounds.top() - shaped.positions[i].y);
      d = std::max(d, bounds.bottom() + shaped.positions[i].y);
    }
  }
  if (ascent) *ascent = a;
  if (descent) *descent = d;
}

float scuzz_skia_font_measure_span(SkTextRange range, float font_px, int style) {
  if (!range.source || !sk_text_valid(range) || range.bytes > INT_MAX) return 0.f;
  return style & 4 ? styled_font(font_px, style).measureText(range.source + range.start,
    range.end - range.start, SkTextEncoding::kUTF8) : shape_text(range, font_px, style).width;
}

void scuzz_skia_canvas_draw_span(void *canvas, SkTextRange range,
                                float x, float y, const void *paint, int style) {
  auto *c = static_cast<CapCanvas *>(canvas);
  auto *p = static_cast<const CapPaint *>(paint);
  if (!c || !c->raw || !p || !range.source || !sk_text_valid(range) || range.bytes > INT_MAX) return;
  const char *text = range.source + range.start;
  size_t bytes = range.end - range.start;
  SkFont font = styled_font(p->text_size, style);
  if (style & 4) c->raw->drawSimpleText(text, bytes, SkTextEncoding::kUTF8, x, y, font, p->paint);
  else draw_shaped(c, range, x, y, font, p->paint, style);
  if (style & 8) {
    float width = scuzz_skia_font_measure_span(range, p->text_size, style);
    c->raw->drawRect(SkRect::MakeXYWH(x, y + p->text_size * 0.1f, width,
                                    std::max(1.f, p->text_size / 16.f)), p->paint);
  }
}

float scuzz_skia_font_measure_string(const char *text, float font_px) {
  if (!text)
    return 0.f;
  return shaped_width(text, std::strlen(text), font_px);
}

float scuzz_skia_font_measure_string_mono(const char *text, float font_px) {
  if (!text)
    return 0.f;
  SkFont font = make_mono_font(font_px);
  return font.measureText(text, std::strlen(text), SkTextEncoding::kUTF8);
}

int scuzz_skia_encode_png(const void *surface, uint8_t **out_bytes,
                          size_t *out_len) {
  auto *s = static_cast<const CapSurface *>(surface);
  if (!s || !s->surface || !out_bytes || !out_len)
    return 0;
  SkPixmap pm;
  if (!s->surface->peekPixels(&pm))
    return 0;
  SkDynamicMemoryWStream stream;
  if (!SkPngEncoder::Encode(&stream, pm, {}))
    return 0;
  sk_sp<SkData> data = stream.detachAsData();
  if (!data)
    return 0;
  auto *buf = static_cast<uint8_t *>(std::malloc(data->size()));
  if (!buf)
    return 0;
  std::memcpy(buf, data->data(), data->size());
  *out_bytes = buf;
  *out_len = data->size();
  return 1;
}

int scuzz_skia_encode_png_to_file(const void *surface, const char *path) {
  uint8_t *bytes = nullptr;
  size_t len = 0;
  if (!path)
    return 0;
  if (!scuzz_skia_encode_png(surface, &bytes, &len))
    return 0;
  SkFILEWStream stream(path);
  bool ok = stream.write(bytes, len);
  std::free(bytes);
  return ok ? 1 : 0;
}

void *scuzz_skia_image_make(const uint8_t *pixels, int width, int height) {
  if (!pixels || width < 1 || height < 1 || width > 4096 || height > 4096)
    return nullptr;
  auto data = SkData::MakeWithCopy(pixels, (size_t)width * height * 4);
  auto image = SkImages::RasterFromData(
      SkImageInfo::Make(width, height, kRGBA_8888_SkColorType, kPremul_SkAlphaType),
      data, (size_t)width * 4);
  return image ? new sk_sp<SkImage>(image) : nullptr;
}
void scuzz_skia_image_unref(void *image) {
  delete static_cast<sk_sp<SkImage> *>(image);
}
int scuzz_skia_image_width(const void *image) {
  auto value = static_cast<const sk_sp<SkImage> *>(image);
  return value && *value ? (*value)->width() : 0;
}
int scuzz_skia_image_height(const void *image) {
  auto value = static_cast<const sk_sp<SkImage> *>(image);
  return value && *value ? (*value)->height() : 0;
}
void scuzz_skia_canvas_draw_image(void *canvas, const void *image, float x,
                                  float y, float w, float h, float opacity) {
  auto target = static_cast<CapCanvas *>(canvas);
  auto value = static_cast<const sk_sp<SkImage> *>(image);
  if (!target || !target->raw || !value || !*value || !(w > 0.f) ||
      !(h > 0.f) || !(opacity > 0.f))
    return;
  SkPaint paint;
  paint.setAlphaf(opacity > 1.f ? 1.f : opacity);
  target->raw->drawImageRect(*value, SkRect::MakeXYWH(x, y, w, h),
                            SkSamplingOptions(SkFilterMode::kLinear), &paint);
}
