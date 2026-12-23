#include "scuzz_ui.h"
#include "sk_capi.h"

#include <math.h>
#include <stddef.h>

/* Compact 24-unit stroke icons. Commands use a 24 by 24 box. */

enum { IK_M = 1, IK_L, IK_C, IK_Z, IK_END };

typedef struct {
  int op;
  float x, y, x1, y1, x2, y2;
} IkCmd;

static int icon_resolve(int glyph) {
  switch (glyph) {
  case 'B':
    return 1;
  case '{':
    return 2;
  case '~':
    return 3;
  case 'W':
    return 4;
  case '[':
    return 5;
  case 'i':
    return 6;
  case '+':
  case 0x102:
    return 7;
  case 0x103:
    return 8;
  case 'v':
  case 0x104:
    return 9;
  case '>':
  case 0x105:
    return 10;
  case '<':
  case 0x106:
    return 11;
  case 'X':
  case 'x':
  case 0x107:
    return 12;
  case 0x100:
    return 13;
  case 0x101:
    return 14;
  default:
    return 0;
  }
}

const char *sz_icon_label(int glyph) {
  switch (icon_resolve(glyph)) {
  case 1:
    return glyph == 'B' ? "B" : "book";
  case 2:
    return glyph == '{' ? "{" : "code";
  case 3:
    return glyph == '~' ? "~" : "link";
  case 4:
    return glyph == 'W' ? "W" : "web";
  case 5:
    return glyph == '[' ? "[" : "gui";
  case 6:
    return glyph == 'i' ? "i" : "install";
  case 7:
    return glyph == '+' ? "+" : "plus";
  case 8:
    return "check";
  case 9:
    return glyph == 'v' ? "v" : "chevronDown";
  case 10:
    return glyph == '>' ? ">" : "chevronRight";
  case 11:
    return glyph == '<' ? "<" : "chevronLeft";
  case 12:
    return (glyph == 'X' || glyph == 'x') ? (glyph == 'X' ? "X" : "x") : "close";
  case 13:
    return "send";
  case 14:
    return "settings";
  default:
    return NULL;
  }
}

int sz_icon_known(int glyph) { return icon_resolve(glyph) != 0; }

static void ik_stroke(SkCanvas *c, const IkCmd *cmds, float ox, float oy, float s,
                      uint32_t argb) {
  SkPath *path = sk_path_new();
  SkPaint *paint;
  float stroke;
  if (!path)
    return;
  for (; cmds->op != IK_END; cmds++) {
    float x = ox + cmds->x * s, y = oy + cmds->y * s;
    if (cmds->op == IK_M)
      sk_path_move_to(path, x, y);
    else if (cmds->op == IK_L)
      sk_path_line_to(path, x, y);
    else if (cmds->op == IK_C)
      sk_path_cubic_to(path, ox + cmds->x1 * s, oy + cmds->y1 * s,
                       ox + cmds->x2 * s, oy + cmds->y2 * s, x, y);
    else if (cmds->op == IK_Z)
      sk_path_close(path);
  }
  paint = sk_paint_new();
  if (paint) {
    stroke = fmaxf(1.f, 2.f * s);
    sk_paint_set_color(paint, sk_color_argb(argb));
    sk_canvas_stroke_path(c, path, stroke, paint);
    sk_paint_delete(paint);
  }
  sk_path_delete(path);
}

static const IkCmd k_book[] = {
    {IK_M, 4, 19.5f, 0, 0, 0, 0}, {IK_C, 6.5f, 17, 4, 18.1f, 5.1f, 17}, {IK_L, 20, 17, 0, 0, 0, 0},
    {IK_L, 20, 4, 0, 0, 0, 0},    {IK_L, 6.5f, 4, 0, 0, 0, 0}, {IK_C, 4, 6.5f, 5.1f, 4, 4, 5.1f},
    {IK_L, 4, 19.5f, 0, 0, 0, 0}, {IK_Z, 0, 0, 0, 0, 0, 0},         {IK_M, 8, 8, 0, 0, 0, 0},         {IK_L, 16, 8, 0, 0, 0, 0},
    {IK_M, 8, 12, 0, 0, 0, 0},    {IK_L, 14, 12, 0, 0, 0, 0},  {IK_END, 0, 0, 0, 0, 0, 0}};
static const IkCmd k_code[] = {{IK_M, 8, 8, 0, 0, 0, 0},  {IK_L, 4, 12, 0, 0, 0, 0}, {IK_L, 8, 16, 0, 0, 0, 0},
                               {IK_M, 16, 8, 0, 0, 0, 0}, {IK_L, 20, 12, 0, 0, 0, 0}, {IK_L, 16, 16, 0, 0, 0, 0},
                               {IK_M, 13, 6, 0, 0, 0, 0}, {IK_L, 11, 18, 0, 0, 0, 0}, {IK_END, 0, 0, 0, 0, 0, 0}};
static const IkCmd k_link[] = {
    {IK_M, 10, 13, 0, 0, 0, 0}, {IK_C, 14, 13, 11.2f, 14.2f, 12.8f, 14.2f},
    {IK_L, 17, 10, 0, 0, 0, 0}, {IK_C, 17, 6, 18.7f, 8.3f, 18.7f, 6.7f},
    {IK_C, 13, 6, 15.3f, 4.3f, 13.7f, 4.3f}, {IK_L, 11.5f, 7.5f, 0, 0, 0, 0},
    {IK_M, 14, 11, 0, 0, 0, 0}, {IK_C, 10, 11, 12.8f, 9.8f, 11.2f, 9.8f},
    {IK_L, 7, 14, 0, 0, 0, 0},  {IK_C, 7, 18, 5.3f, 15.7f, 5.3f, 17.3f},
    {IK_C, 11, 18, 8.7f, 19.7f, 10.3f, 19.7f}, {IK_L, 12.5f, 16.5f, 0, 0, 0, 0},
    {IK_END, 0, 0, 0, 0, 0, 0}};
static const IkCmd k_web[] = {
    {IK_M, 12, 3, 0, 0, 0, 0},  {IK_C, 12, 21, 7, 3, 3, 7},     {IK_C, 12, 3, 21, 7, 17, 3},
    {IK_M, 3, 12, 0, 0, 0, 0},  {IK_L, 21, 12, 0, 0, 0, 0}, {IK_M, 12, 3, 0, 0, 0, 0},  {IK_C, 12, 21, 15, 7, 15, 17},
    {IK_M, 12, 3, 0, 0, 0, 0},  {IK_C, 12, 21, 9, 7, 9, 17},    {IK_END, 0, 0, 0, 0, 0, 0}};
static const IkCmd k_gui[] = {{IK_M, 4, 6, 0, 0, 0, 0},  {IK_L, 20, 6, 0, 0, 0, 0}, {IK_L, 20, 18, 0, 0, 0, 0},
                              {IK_L, 4, 18, 0, 0, 0, 0}, {IK_Z, 0, 0, 0, 0, 0, 0},        {IK_M, 4, 9, 0, 0, 0, 0},
                              {IK_L, 20, 9, 0, 0, 0, 0}, {IK_END, 0, 0, 0, 0, 0, 0}};
static const IkCmd k_install[] = {{IK_M, 12, 4, 0, 0, 0, 0},  {IK_L, 12, 14, 0, 0, 0, 0}, {IK_M, 8, 10, 0, 0, 0, 0},
                                  {IK_L, 12, 14, 0, 0, 0, 0}, {IK_L, 16, 10, 0, 0, 0, 0}, {IK_M, 5, 19, 0, 0, 0, 0},
                                  {IK_L, 19, 19, 0, 0, 0, 0}, {IK_END, 0, 0, 0, 0, 0, 0}};
static const IkCmd k_plus[] = {
    {IK_M, 12, 5, 0, 0, 0, 0}, {IK_L, 12, 19, 0, 0, 0, 0}, {IK_M, 5, 12, 0, 0, 0, 0}, {IK_L, 19, 12, 0, 0, 0, 0}, {IK_END, 0, 0, 0, 0, 0, 0}};
static const IkCmd k_check[] = {
    {IK_M, 5, 12, 0, 0, 0, 0}, {IK_L, 10, 17, 0, 0, 0, 0}, {IK_L, 19, 7, 0, 0, 0, 0}, {IK_END, 0, 0, 0, 0, 0, 0}};
static const IkCmd k_chevron_down[] = {
    {IK_M, 6, 9, 0, 0, 0, 0}, {IK_L, 12, 15, 0, 0, 0, 0}, {IK_L, 18, 9, 0, 0, 0, 0}, {IK_END, 0, 0, 0, 0, 0, 0}};
static const IkCmd k_chevron_right[] = {
    {IK_M, 9, 6, 0, 0, 0, 0}, {IK_L, 15, 12, 0, 0, 0, 0}, {IK_L, 9, 18, 0, 0, 0, 0}, {IK_END, 0, 0, 0, 0, 0, 0}};
static const IkCmd k_chevron_left[] = {
    {IK_M, 15, 6, 0, 0, 0, 0}, {IK_L, 9, 12, 0, 0, 0, 0}, {IK_L, 15, 18, 0, 0, 0, 0}, {IK_END, 0, 0, 0, 0, 0, 0}};
static const IkCmd k_close[] = {{IK_M, 6, 6, 0, 0, 0, 0},  {IK_L, 18, 18, 0, 0, 0, 0}, {IK_M, 18, 6, 0, 0, 0, 0},
                                {IK_L, 6, 18, 0, 0, 0, 0}, {IK_END, 0, 0, 0, 0, 0, 0}};
static const IkCmd k_send[] = {{IK_M, 4, 12, 0, 0, 0, 0}, {IK_L, 20, 4, 0, 0, 0, 0}, {IK_L, 14, 20, 0, 0, 0, 0},
                               {IK_L, 12, 13, 0, 0, 0, 0}, {IK_Z, 0, 0, 0, 0, 0, 0},       {IK_M, 12, 13, 0, 0, 0, 0},
                               {IK_L, 20, 4, 0, 0, 0, 0},  {IK_END, 0, 0, 0, 0, 0, 0}};
static const IkCmd k_settings[] = {
    {IK_M, 12, 9, 0, 0, 0, 0},  {IK_C, 12, 15, 10.3f, 9, 9, 10.3f},
    {IK_C, 12, 9, 9, 13.7f, 10.3f, 15}, {IK_M, 12, 3, 0, 0, 0, 0},
    {IK_L, 12, 6, 0, 0, 0, 0},  {IK_M, 12, 18, 0, 0, 0, 0}, {IK_L, 12, 21, 0, 0, 0, 0}, {IK_M, 3, 12, 0, 0, 0, 0},
    {IK_L, 6, 12, 0, 0, 0, 0},  {IK_M, 18, 12, 0, 0, 0, 0}, {IK_L, 21, 12, 0, 0, 0, 0}, {IK_M, 5.6f, 5.6f, 0, 0, 0, 0},
    {IK_L, 7.8f, 7.8f, 0, 0, 0, 0}, {IK_M, 16.2f, 16.2f, 0, 0, 0, 0}, {IK_L, 18.4f, 18.4f, 0, 0, 0, 0},
    {IK_M, 18.4f, 5.6f, 0, 0, 0, 0}, {IK_L, 16.2f, 7.8f, 0, 0, 0, 0}, {IK_M, 7.8f, 16.2f, 0, 0, 0, 0},
    {IK_L, 5.6f, 18.4f, 0, 0, 0, 0}, {IK_END, 0, 0, 0, 0, 0, 0}};

void sz_icon_paint(void *canvas, int glyph, float x, float y, float size,
                   uint32_t argb) {
  SkCanvas *c = (SkCanvas *)canvas;
  const IkCmd *cmds = NULL;
  float s, ox, oy;
  if (!c || !(size > 0.f))
    return;
  switch (icon_resolve(glyph)) {
  case 1:
    cmds = k_book;
    break;
  case 2:
    cmds = k_code;
    break;
  case 3:
    cmds = k_link;
    break;
  case 4:
    cmds = k_web;
    break;
  case 5:
    cmds = k_gui;
    break;
  case 6:
    cmds = k_install;
    break;
  case 7:
    cmds = k_plus;
    break;
  case 8:
    cmds = k_check;
    break;
  case 9:
    cmds = k_chevron_down;
    break;
  case 10:
    cmds = k_chevron_right;
    break;
  case 11:
    cmds = k_chevron_left;
    break;
  case 12:
    cmds = k_close;
    break;
  case 13:
    cmds = k_send;
    break;
  case 14:
    cmds = k_settings;
    break;
  default:
    return;
  }
  s = size / 24.f;
  ox = x;
  oy = y;
  ik_stroke(c, cmds, ox, oy, s, argb);
}
