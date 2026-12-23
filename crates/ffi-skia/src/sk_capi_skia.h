/* Internal ABI between sk_capi_skia.cpp (Skia backend) and
 * sk_capi_skia_bridge.c (sk_capi.h wrappers). Opaque void * keeps Sk* types
 * out of the C TU. Both TUs include this header so the compiler checks that
 * definitions match declarations. */
#ifndef SK_CAPI_SKIA_H
#define SK_CAPI_SKIA_H

#include <stddef.h>
#include "../include/sk_text.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void *scuzz_skia_surface_make(int width, int height);
void scuzz_skia_surface_unref(void *surface);
void *scuzz_skia_surface_get_canvas(void *surface);
int scuzz_skia_surface_width(const void *surface);
int scuzz_skia_surface_height(const void *surface);
const uint8_t *scuzz_skia_surface_peek_pixels(const void *surface,
                                              size_t *out_size);
void *scuzz_skia_image_make(const uint8_t *pixels, int width, int height);
void scuzz_skia_image_unref(void *image);
int scuzz_skia_image_width(const void *image);
int scuzz_skia_image_height(const void *image);
void scuzz_skia_canvas_draw_image(void *canvas, const void *image, float x,
                                  float y, float w, float h, float opacity);
void scuzz_skia_canvas_clear(void *canvas, uint8_t r, uint8_t g, uint8_t b,
                             uint8_t a);
void scuzz_skia_canvas_draw_rect(void *canvas, float x, float y, float w,
                                 float h, const void *paint);
void scuzz_skia_canvas_draw_rrect(void *canvas, float x, float y, float w,
                                  float h, float radius, const void *paint);
void scuzz_skia_canvas_stroke_rrect(void *canvas, float x, float y, float w,
                                    float h, float radius, float stroke,
                                    const void *paint);
void scuzz_skia_canvas_draw_rrect_shadow(void *canvas, float x, float y, float w,
                                         float h, float radius, float dx,
                                         float dy, float blur, uint8_t r,
                                         uint8_t g, uint8_t b, uint8_t a);
void scuzz_skia_canvas_draw_rrect_linear(void *canvas, float x, float y, float w,
                                         float h, float radius, float x0,
                                         float y0, float x1, float y1,
                                         uint8_t r0, uint8_t g0, uint8_t b0,
                                         uint8_t a0, uint8_t r1, uint8_t g1,
                                         uint8_t b1, uint8_t a1);
void scuzz_skia_canvas_draw_string(void *canvas, const char *text, float x,
                                   float y, const void *paint);
void scuzz_skia_canvas_draw_string_mono(void *canvas, const char *text, float x,
                                        float y, const void *paint);
void scuzz_skia_canvas_save(void *canvas);
int scuzz_skia_canvas_save_layer_alpha(void *canvas, uint8_t alpha);
void scuzz_skia_canvas_restore(void *canvas);
int scuzz_skia_canvas_scale(void *canvas, float factor, float pivot_x, float pivot_y);
int scuzz_skia_canvas_rotate(void *canvas, float degrees, float pivot_x, float pivot_y);
void scuzz_skia_canvas_clip_rect(void *canvas, float x, float y, float w,
                                 float h);
void scuzz_skia_canvas_clip_rrect(void *canvas, float x, float y, float w,
                                  float h, float radius);
void *scuzz_skia_path_new(void);
void scuzz_skia_path_delete(void *path);
void scuzz_skia_path_move_to(void *path, float x, float y);
void scuzz_skia_path_line_to(void *path, float x, float y);
void scuzz_skia_path_quad_to(void *path, float cx, float cy, float x, float y);
void scuzz_skia_path_cubic_to(void *path, float c1x, float c1y, float c2x,
                              float c2y, float x, float y);
void scuzz_skia_path_close(void *path);
void scuzz_skia_canvas_draw_path(void *canvas, const void *path,
                                 const void *paint);
void scuzz_skia_canvas_stroke_path(void *canvas, const void *path, float stroke,
                                   const void *paint);
void *scuzz_skia_paint_new(void);
void scuzz_skia_paint_delete(void *paint);
void scuzz_skia_paint_set_color(void *paint, uint8_t r, uint8_t g, uint8_t b,
                                uint8_t a);
void scuzz_skia_paint_set_text_size(void *paint, float size);
float scuzz_skia_paint_get_text_size(const void *paint);
void scuzz_skia_font_text_positions(SkTextRange text, float font_px, int style, float *leading, float *trailing);
void scuzz_skia_text_cluster_breaks(const char *text, size_t bytes, uint8_t *breaks);
void scuzz_skia_font_metrics(float font_px, int style, float *ascent, float *descent);
void scuzz_skia_font_span_metrics(SkTextRange text, float font_px, int style, float *ascent, float *descent);
float scuzz_skia_font_measure_span(SkTextRange text, float font_px, int style);
void scuzz_skia_canvas_draw_span(void *canvas, SkTextRange text,
                                float x, float y, const void *paint, int style);
float scuzz_skia_font_measure_string(const char *text, float font_px);
float scuzz_skia_font_measure_string_mono(const char *text, float font_px);
int scuzz_skia_encode_png(const void *surface, uint8_t **out_bytes,
                          size_t *out_len);
int scuzz_skia_encode_png_to_file(const void *surface, const char *path);

#ifdef __cplusplus
}
#endif

#endif /* SK_CAPI_SKIA_H */
