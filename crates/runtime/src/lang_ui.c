#define _POSIX_C_SOURCE 200809L

#include "scuzz_ui.h"
#include "scuzz_embedder.h"
#include "scuzz_mobile.h"

#include "ui_script.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/html5.h>
#include "web.h"
#endif

/* Parse SCUZZ_UI_RUNTIME. Unset or empty means Headless. Reject any other
   unknown value: a typo must not silently run Headless. */
static SzUiRuntimeKind parse_runtime_kind(const char *rt) {
  if (!rt || !rt[0] || strcasecmp(rt, "headless") == 0)
    return SZ_UI_RUNTIME_HEADLESS;
  if (strcasecmp(rt, "desktop") == 0)
    return SZ_UI_RUNTIME_DESKTOP;
  if (strcasecmp(rt, "mobile") == 0)
    return SZ_UI_RUNTIME_MOBILE;
  sz_panic("SCUZZ_UI_RUNTIME must be headless, desktop, or mobile");
}

static void fill_cfg(SzUiConfig *cfg, int width, int height) {
  double scale = 1.0;
  memset(cfg, 0, sizeof(*cfg));
  cfg->kind = parse_runtime_kind(getenv("SCUZZ_UI_RUNTIME"));
#ifdef __EMSCRIPTEN__
  cfg->kind = SZ_UI_RUNTIME_WEB;
#endif
  cfg->width = width;
  cfg->height = height;
  cfg->title = sz_ui_default_title();
  const char *reduced = getenv("SCUZZ_UI_REDUCED_MOTION");
  cfg->reduced_motion = reduced && !strcmp(reduced, "1");
  sz_ui_resolve_headless_size(&cfg->width, &cfg->height, &scale);
  cfg->scale = scale;
#ifdef __EMSCRIPTEN__
  cfg->scale = emscripten_get_device_pixel_ratio();
#endif
}

/* --- View builders ------------------------------------------------------- */

SzView *sz_lang_view_text(SzString *text) {
  SzView *view = sz_view_text(text ? sz_string_cstr(text) : "");
  sz_view_set_graph_n(view, "View.text", 0, 1, sz_view_graph_string(text));
  return view;
}

SzView *sz_lang_view_button(SzString *label, SzViewTapFn tap, void *env) {
  SzView *view = sz_view_button(label ? sz_string_cstr(label) : "", tap, env);
  sz_view_set_graph_n(view, "View.button", 0, 2, sz_view_graph_string(label),
                      sz_view_graph_handle());
  return view;
}

SzView *sz_lang_view_icon_button(SzString *label, SzViewTapFn tap, void *env) {
  SzView *view = sz_view_icon_button(label ? sz_string_cstr(label) : "", tap, env);
  sz_view_set_graph_n(view, "View.iconButton", 0, 2, sz_view_graph_string(label),
                      sz_view_graph_handle());
  return view;
}

SzView *sz_lang_view_fab(SzString *label, SzViewTapFn tap, void *env) {
  SzView *view = sz_view_fab(label ? sz_string_cstr(label) : "", tap, env);
  sz_view_set_graph_n(view, "View.fab", 0, 2, sz_view_graph_string(label),
                      sz_view_graph_handle());
  return view;
}

SzView *sz_lang_view_outlined_button(SzString *label, SzViewTapFn tap,
                                    void *env) {
  SzView *view = sz_view_outlined_button(label ? sz_string_cstr(label) : "", tap, env);
  sz_view_set_graph_n(view, "View.outlinedButton", 0, 2, sz_view_graph_string(label),
                      sz_view_graph_handle());
  return view;
}

SzView *sz_lang_view_text_button(SzString *label, SzViewTapFn tap, void *env) {
  SzView *view = sz_view_text_button(label ? sz_string_cstr(label) : "", tap, env);
  sz_view_set_graph_n(view, "View.textButton", 0, 2, sz_view_graph_string(label),
                      sz_view_graph_handle());
  return view;
}

SzView *sz_lang_view_danger_button(SzString *label, SzViewTapFn tap, void *env) {
  SzView *view = sz_view_danger_button(label ? sz_string_cstr(label) : "", tap, env);
  sz_view_set_graph_n(view, "View.dangerButton", 0, 2, sz_view_graph_string(label),
                      sz_view_graph_handle());
  return view;
}

SzView *sz_lang_view_icon_leading_button(int64_t glyph, SzString *label,
                                        SzViewTapFn tap, void *env) {
  SzView *view = sz_view_icon_leading_button((int)glyph, label ? sz_string_cstr(label) : "",
                                            tap, env);
  sz_view_set_graph_n(view, "View.iconLeadingButton", 0, 3, sz_view_graph_i64(glyph),
                      sz_view_graph_string(label), sz_view_graph_handle());
  return view;
}

SzView *sz_lang_view_action_text(const SzText *text, SzViewTapFn tap, void *env) {
  SzView *view = sz_view_action_text(text, tap, env);
  sz_view_set_graph_n(view, "View.actionText", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_handle());
  return view;
}

SzView *sz_lang_view_vertical_divider(void) {
  SzView *view = sz_view_vertical_divider();
  sz_view_set_graph_n(view, "View.verticalDivider", 0, 0);
  return view;
}

SzView *sz_lang_view_checkbox(SzSignalInt *sig, SzString *label) {
  SzView *view = sz_view_checkbox(sig, label ? sz_string_cstr(label) : "");
  sz_view_set_graph_n(view, "View.checkbox", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_string(label));
  return view;
}

SzView *sz_lang_view_radio(SzSignalInt *sig, int64_t value, SzString *label) {
  SzView *view = sz_view_radio(sig, value, label ? sz_string_cstr(label) : "");
  sz_view_set_graph_n(view, "View.radio", 0, 3, sz_view_graph_handle(),
                      sz_view_graph_i64(value), sz_view_graph_string(label));
  return view;
}

SzView *sz_lang_view_slider(SzSignalInt *sig, SzString *label, int64_t minimum, int64_t maximum, int64_t step) {
  SzView *view = sz_view_slider(sig, sz_string_cstr(label), minimum, maximum, step);
  sz_view_set_graph_n(view, "View.slider", 0, 5, sz_view_graph_handle(),
                      sz_view_graph_string(label), sz_view_graph_i64(minimum),
                      sz_view_graph_i64(maximum), sz_view_graph_i64(step));
  return view;
}

SzView *sz_lang_view_progress(SzSignalInt *sig, SzString *label) {
  SzView *view = sz_view_progress(sig, sz_string_cstr(label));
  sz_view_set_graph_n(view, "View.progress", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_string(label));
  return view;
}

SzView *sz_lang_view_circular_progress(SzSignalInt *sig, SzString *label) {
  SzView *view = sz_view_circular_progress(sig, sz_string_cstr(label));
  sz_view_set_graph_n(view, "View.circularProgress", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_string(label));
  return view;
}

SzView *sz_lang_view_busy(SzSignalInt *value, SzSignalInt *mode, SzString *label) {
  SzView *view = sz_view_busy(value, mode, label ? sz_string_cstr(label) : "");
  sz_view_set_graph_n(view, "View.busy", 0, 3, sz_view_graph_handle(),
                      sz_view_graph_handle(), sz_view_graph_string(label));
  return view;
}

SzView *sz_lang_view_avatar(SzString *label) {
  SzView *view = sz_view_avatar(label ? sz_string_cstr(label) : "");
  sz_view_set_graph_n(view, "View.avatar", 0, 1, sz_view_graph_string(label));
  return view;
}

SzView *sz_lang_view_switch(SzSignalInt *sig, SzString *label) {
  SzView *view = sz_view_switch(sig, label ? sz_string_cstr(label) : "");
  sz_view_set_graph_n(view, "View.switch", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_string(label));
  return view;
}

SzView *sz_lang_view_chip(SzSignalInt *sig, SzString *label) {
  SzView *view = sz_view_chip(sig, label ? sz_string_cstr(label) : "");
  sz_view_set_graph_n(view, "View.chip", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_string(label));
  return view;
}

SzView *sz_lang_view_filter_chip(SzSignalInt *sig, SzString *label) {
  SzView *view = sz_view_filter_chip(sig, label ? sz_string_cstr(label) : "");
  sz_view_set_graph_n(view, "View.filterChip", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_string(label));
  return view;
}

SzView *sz_lang_view_choice_chip(SzSignalInt *sig, int64_t value,
                                SzString *label) {
  SzView *view = sz_view_choice_chip(sig, value, label ? sz_string_cstr(label) : "");
  sz_view_set_graph_n(view, "View.choiceChip", 0, 3, sz_view_graph_handle(),
                      sz_view_graph_i64(value), sz_view_graph_string(label));
  return view;
}

SzView *sz_lang_view_action_chip(SzString *label, SzViewTapFn tap, void *env) {
  SzView *view = sz_view_action_chip(label ? sz_string_cstr(label) : "", tap, env);
  sz_view_set_graph_n(view, "View.actionChip", 0, 2, sz_view_graph_string(label),
                      sz_view_graph_handle());
  return view;
}

SzView *sz_lang_view_input_chip(SzSignalInt *sig, SzString *label) {
  SzView *view = sz_view_input_chip(sig, label ? sz_string_cstr(label) : "");
  sz_view_set_graph_n(view, "View.inputChip", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_string(label));
  return view;
}

SzView *sz_lang_view_list_tile(SzString *title, SzView *trailing) {
  SzView *view = sz_view_list_tile(title ? sz_string_cstr(title) : "", trailing);
  if (trailing)
    sz_view_set_graph_n(view, "View.listTile", 0, 2, sz_view_graph_string(title),
                        sz_view_graph_view(trailing));
  else
    sz_view_set_graph_n(view, "View.listTile", 0, 1, sz_view_graph_string(title));
  return view;
}

SzView *sz_lang_view_checkbox_list_tile(SzSignalInt *sig, SzString *title) {
  SzView *view = sz_view_checkbox_list_tile(sig, title ? sz_string_cstr(title) : "");
  sz_view_set_graph_n(view, "View.checkboxListTile", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_string(title));
  return view;
}

SzView *sz_lang_view_switch_list_tile(SzSignalInt *sig, SzString *title) {
  SzView *view = sz_view_switch_list_tile(sig, title ? sz_string_cstr(title) : "");
  sz_view_set_graph_n(view, "View.switchListTile", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_string(title));
  return view;
}

SzView *sz_lang_view_radio_list_tile(SzSignalInt *sig, int64_t value,
                                    SzString *title) {
  SzView *view = sz_view_radio_list_tile(sig, value, title ? sz_string_cstr(title) : "");
  sz_view_set_graph_n(view, "View.radioListTile", 0, 3, sz_view_graph_handle(),
                      sz_view_graph_i64(value), sz_view_graph_string(title));
  return view;
}

SzView *sz_lang_view_select(SzSignalInt *sig, SzString *label, SzSignalList *choices, SzSignalStr *text) {
  SzView *view = sz_view_select(sig, sz_string_cstr(label), choices, text);
  if (text)
    sz_view_set_graph_n(view, "View.select", 0, 4, sz_view_graph_handle(),
                        sz_view_graph_string(label), sz_view_graph_handle(),
                        sz_view_graph_handle());
  else
    sz_view_set_graph_n(view, "View.select", 0, 3, sz_view_graph_handle(),
                        sz_view_graph_string(label), sz_view_graph_handle());
  return view;
}

SzView *sz_lang_view_segmented(SzSignalInt *sig, SzString *label, SzList *choices) {
  int64_t count = sz_list_len(choices);
  if (count > INT_MAX) sz_panic("Too many segmented choices");
  const char **labels = count ? sz_alloc((size_t)count * sizeof(*labels)) : NULL;
  int i = 0;
  for (const SzList *cell = choices; cell; cell = cell->tail)
    labels[i++] = sz_string_cstr(cell->head);
  SzView *view = sz_view_segmented(sig, sz_string_cstr(label), labels, (int)count);
  sz_free(labels);
  sz_view_set_graph_n(view, "View.segmented", 0, 3, sz_view_graph_handle(),
                      sz_view_graph_string(label), sz_view_graph_list(choices));
  return view;
}

SzView *sz_lang_view_badge(SzSignalInt *sig, SzView *child) {
  SzView *view = sz_view_badge(sig, child);
  sz_view_set_graph_n(view, "View.badge", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_section(SzString *id, SzString *title, SzView *child) {
  SzView *view = sz_view_section(id ? sz_string_cstr(id) : "",
                                title ? sz_string_cstr(title) : "", child);
  sz_view_set_graph_n(view, "View.section", 0, 3, sz_view_graph_string(id),
                      sz_view_graph_string(title), sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_index_book(SzSignalInt *selected, SzView *sections) {
  SzView *column = sz_view_column_graph(sections);
  SzView *view = sz_view_index_book(selected, sections);
  sz_view_set_graph_n(view, "View.indexBook", 0, 2, sz_view_graph_handle(), column);
  return view;
}

SzView *sz_lang_view_app_shell(SzView *bar, SzView *body) {
  SzView *view = sz_view_app_shell(bar, body);
  sz_view_set_graph_n(view, "View.appShell", 0, 2, sz_view_graph_view(bar),
                      sz_view_graph_view(body));
  return view;
}

SzView *sz_lang_view_app_bar(SzView *title, SzView *actions) {
  SzView *view = sz_view_app_bar(title, actions);
  sz_view_set_graph_n(view, "View.appBar", 0, 2, sz_view_graph_view(title),
                      sz_view_graph_view(actions));
  return view;
}

SzView *sz_lang_view_tabs(SzSignalInt *selected, SzView *sections) {
  SzView *column = sz_view_column_graph(sections);
  SzView *view = sz_view_tabs(selected, sections);
  sz_view_set_graph_n(view, "View.tabs", 0, 2, sz_view_graph_handle(), column);
  return view;
}

SzView *sz_lang_view_card(SzView *child) {
  SzView *view = sz_view_card(child);
  sz_view_set_graph_n(view, "View.card", 0, 1, sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_tooltip(SzString *message, SzView *child) {
  SzView *view = sz_view_tooltip(message ? sz_string_cstr(message) : "", child);
  sz_view_set_graph_n(view, "View.tooltip", 0, 2, sz_view_graph_string(message),
                      sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_on_secondary(SzView *child, SzViewTapFn tap, void *env) {
  SzView *view = sz_view_on_secondary(child, tap, env);
  sz_view_set_graph_n(view, "View.onSecondary", 0, 2, sz_view_graph_view(child),
                      sz_view_graph_handle());
  return view;
}

SzView *sz_lang_view_on_submit(SzView *field, SzViewTapFn tap, void *env) {
  return sz_view_on_submit(field, tap, env);
}

SzView *sz_lang_view_focus_group(SzView *child) {
  SzView *view = sz_view_focus_group(child);
  sz_view_set_graph_n(view, "View.focusGroup", 0, 1, sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_placeholder(SzView *child) {
  SzView *view = sz_view_placeholder(child);
  sz_view_set_graph_n(view, "View.placeholder", 0, 1, sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_radio_group(SzString *label, SzView *child) {
  SzView *view = sz_view_radio_group(label ? sz_string_cstr(label) : "", child);
  sz_view_set_graph_n(view, "View.radioGroup", 0, 2, sz_view_graph_string(label),
                      sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_semantics(SzString *label, SzView *child) {
  SzView *view = sz_view_semantics(label ? sz_string_cstr(label) : "", child);
  sz_view_set_graph_n(view, "View.semantics", 0, 2, sz_view_graph_string(label),
                      sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_merge_semantics(SzString *label, SzView *child) {
  SzView *view = sz_view_merge_semantics(label ? sz_string_cstr(label) : "", child);
  sz_view_set_graph_n(view, "View.mergeSemantics", 0, 2, sz_view_graph_string(label),
                      sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_ink_well(SzString *label, SzViewTapFn tap, void *env,
                             SzView *child) {
  SzView *view = sz_view_ink_well(label ? sz_string_cstr(label) : "", tap, env, child);
  sz_view_set_graph_n(view, "View.inkWell", 0, 3, sz_view_graph_string(label),
                      sz_view_graph_handle(), sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_visibility(SzSignalInt *sig, SzView *child) {
  SzView *view = sz_view_visibility(sig, child);
  sz_view_set_graph_n(view, "View.visibility", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_offstage(SzSignalInt *sig, SzView *child) {
  SzView *view = sz_view_offstage(sig, child);
  sz_view_set_graph_n(view, "View.offstage", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_unconstrained_box(SzView *child) {
  SzView *view = sz_view_unconstrained_box(child);
  sz_view_set_graph_n(view, "View.unconstrainedBox", 0, 1, sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_divider(void) {
  SzView *view = sz_view_divider();
  sz_view_set_graph_n(view, "View.divider", 0, 0);
  return view;
}

SzView *sz_lang_view_expansion_tile(SzSignalInt *sig, SzString *title,
                                   SzView *child) {
  SzView *view = sz_view_expansion_tile(sig, title ? sz_string_cstr(title) : "", child);
  sz_view_set_graph_n(view, "View.expansionTile", 0, 3, sz_view_graph_handle(),
                      sz_view_graph_string(title), sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_column(void) {
  SzView *view = sz_view_column();
  sz_view_set_graph_n(view, "View.column", 1, 0);
  return view;
}

SzView *sz_lang_view_row(void) {
  SzView *view = sz_view_row();
  sz_view_set_graph_n(view, "View.row", 1, 0);
  return view;
}

SzView *sz_lang_view_wrap(void) {
  SzView *view = sz_view_wrap();
  sz_view_set_graph_n(view, "View.wrap", 1, 0);
  return view;
}

SzView *sz_lang_view_breadcrumb(void) {
  SzView *view = sz_view_breadcrumb();
  sz_view_set_graph_n(view, "View.breadcrumb", 1, 0);
  return view;
}

SzView *sz_lang_view_grid(int64_t cols) {
  SzView *view = sz_view_grid((int)cols);
  sz_view_set_graph_n(view, "View.grid", 2, 1, sz_view_graph_i64(cols));
  return view;
}

SzView *sz_lang_view_auto_grid(int64_t min_width) {
  int width = min_width < 1 ? 1 : min_width > INT_MAX ? INT_MAX : (int)min_width;
  SzView *view = sz_view_auto_grid(width);
  sz_view_set_graph_n(view, "View.autoGrid", 2, 1, sz_view_graph_i64(min_width));
  return view;
}

SzView *sz_lang_view_stack(void) {
  SzView *view = sz_view_stack();
  sz_view_set_graph_n(view, "View.stack", 1, 0);
  return view;
}

SzView *sz_lang_view_each(SzSignalList *sig) {
  SzView *view = sz_view_each(sig);
  sz_view_set_graph_n(view, "View.each", 0, 1, sz_view_graph_handle());
  return view;
}

SzView *sz_lang_view_each_map(SzSignalList *sig, SzViewEachFn fn, void *env) {
  SzView *view = sz_view_each_map(sig, fn, env);
  sz_view_set_graph_n(view, "View.each", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_handle());
  return view;
}

SzView *sz_lang_view_scroll(SzView *child) {
  SzView *view = sz_view_scroll(child);
  sz_view_set_graph_n(view, "View.scroll", 0, 1, sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_scroll_h(SzView *child) {
  SzView *view = sz_view_scroll_h(child);
  sz_view_set_graph_n(view, "View.scrollH", 0, 1, sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_expanded(int64_t weight, SzView *child) {
  SzView *view = sz_view_expanded(weight, child);
  sz_view_set_graph_n(view, "View.expanded", 0, 2, sz_view_graph_i64(weight),
                      sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_center(SzView *child) {
  SzView *view = sz_view_center(child);
  sz_view_set_graph_n(view, "View.center", 0, 1, sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_positioned(int64_t x, int64_t y, SzView *child) {
  SzView *view = sz_view_positioned((int)x, (int)y, child);
  sz_view_set_graph_n(view, "View.positioned", 0, 3, sz_view_graph_i64(x),
                      sz_view_graph_i64(y), sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_padding(int64_t pad, SzView *child) {
  SzView *view = sz_view_padding((int)pad, child);
  sz_view_set_graph_n(view, "View.padding", 0, 2, sz_view_graph_i64(pad),
                      sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_sized(int64_t w, int64_t h, SzView *child) {
  SzView *view = sz_view_sized((int)w, (int)h, child);
  sz_view_set_graph_n(view, "View.sized", 0, 3, sz_view_graph_i64(w),
                      sz_view_graph_i64(h), sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_min_size(int64_t w, int64_t h, SzView *child) {
  SzView *view = sz_view_min_size((int)w, (int)h, child);
  sz_view_set_graph_n(view, "View.minSize", 0, 3, sz_view_graph_i64(w),
                      sz_view_graph_i64(h), sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_max_size(int64_t w, int64_t h, SzView *child) {
  SzView *view = sz_view_max_size((int)w, (int)h, child);
  sz_view_set_graph_n(view, "View.maxSize", 0, 3, sz_view_graph_i64(w),
                      sz_view_graph_i64(h), sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_theme(const SzTheme *theme, SzView *child) {
  SzView *view = sz_view_theme(theme, child);
  sz_view_set_graph_n(view, "View.theme", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_text_color(int64_t argb, SzView *child) {
  SzView *view = sz_view_text_color((uint32_t)argb, child);
  sz_view_set_graph_n(view, "View.textColor", 0, 2, sz_view_graph_i64(argb),
                      sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_font_size(int64_t n, SzView *child) {
  SzView *view = sz_view_font_size((int)n, child);
  sz_view_set_graph_n(view, "View.fontSize", 0, 2, sz_view_graph_i64(n),
                      sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_background(int64_t argb, SzView *child) {
  SzView *view = sz_view_background((uint32_t)argb, child);
  sz_view_set_graph_n(view, "View.background", 0, 2, sz_view_graph_i64(argb),
                      sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_border(int64_t n, int64_t argb, SzView *child) {
  SzView *view = sz_view_border((int)n, (uint32_t)argb, child);
  sz_view_set_graph_n(view, "View.border", 0, 3, sz_view_graph_i64(n),
                      sz_view_graph_i64(argb), sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_aspect_ratio(int64_t rw, int64_t rh, SzView *child) {
  SzView *view = sz_view_aspect_ratio((int)rw, (int)rh, child);
  sz_view_set_graph_n(view, "View.aspectRatio", 0, 3, sz_view_graph_i64(rw),
                      sz_view_graph_i64(rh), sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_fraction(int64_t wpct, int64_t hpct, SzView *child) {
  SzView *view = sz_view_fraction((int)wpct, (int)hpct, child);
  sz_view_set_graph_n(view, "View.fraction", 0, 3, sz_view_graph_i64(wpct),
                      sz_view_graph_i64(hpct), sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_text_field(SzSignalStr *text, SzString *placeholder) {
  SzView *view = sz_view_text_field(text, placeholder ? sz_string_cstr(placeholder) : "");
  sz_view_set_graph_n(view, "View.textField", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_string(placeholder));
  return view;
}

SzView *sz_lang_view_editor(SzSignalStr *text) {
  SzView *view = sz_view_editor(text);
  sz_view_set_graph_n(view, "View.editor", 0, 1, sz_view_graph_handle());
  return view;
}

SzView *sz_lang_view_split(SzSignalInt *frac, SzString *label, SzView *start, SzView *end) {
  SzView *view = sz_view_split(frac, sz_string_cstr(label), start, end);
  sz_view_set_graph_n(view, "View.split", 0, 4, sz_view_graph_handle(),
                      sz_view_graph_string(label), sz_view_graph_view(start),
                      sz_view_graph_view(end));
  return view;
}

SzView *sz_lang_view_overlay(SzSignalInt *open, SzString *label, SzView *child) {
  SzView *view = sz_view_overlay(open, sz_string_cstr(label), child);
  sz_view_set_graph_n(view, "View.overlay", 0, 3, sz_view_graph_handle(),
                      sz_view_graph_string(label), sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_icon(int64_t glyph, int64_t argb) {
  SzView *view = sz_view_icon((int)glyph, (uint32_t)argb);
  sz_view_set_graph_n(view, "View.icon", 0, 2, sz_view_graph_i64(glyph),
                      sz_view_graph_i64(argb));
  return view;
}

SzView *sz_lang_view_image(SzImage *image, SzString *label) {
  SzView *view = sz_view_image(image, label ? sz_string_cstr(label) : "");
  sz_view_set_graph_n(view, "View.image", 0, 2, sz_view_graph_handle(),
                      sz_view_graph_string(label));
  return view;
}

SzView *sz_lang_view_link(SzString *label, SzString *route) {
  SzView *view = sz_view_link(label ? sz_string_cstr(label) : "",
                              route ? sz_string_cstr(route) : "");
  sz_view_set_graph_n(view, "View.link", 0, 2, sz_view_graph_string(label),
                      sz_view_graph_string(route));
  return view;
}

SzView *sz_lang_view_nav_tile(int64_t glyph, SzString *title, SzString *route) {
  SzView *view = sz_view_nav_tile((int)glyph, title ? sz_string_cstr(title) : "",
                                  route ? sz_string_cstr(route) : "");
  sz_view_set_graph_n(view, "View.navTile", 0, 3, sz_view_graph_i64(glyph),
                      sz_view_graph_string(title), sz_view_graph_string(route));
  return view;
}

/* Codegen declares this as returning ptr: Scuzz Unit is a null pointer.
   Do not change the return type to void. */
void *sz_lang_view_add_children(SzView *parent, const SzList *children) {
  for (const SzList *cell = children; cell; cell = cell->tail) {
    SzView *child = cell->head;
    sz_retain(child);
    sz_view_add_child(parent, child);
  }
  return NULL;
}

SzView *sz_lang_view_show_when(SzSignalInt *sig, int64_t value, SzView *child) {
  SzView *view = sz_view_show_when(sig, value, child);
  sz_view_push_show_when(view, value);
  return view;
}

SzView *sz_lang_view_bind_text(SzSignalStr *sig) {
  SzView *view = sz_view_text_signal_str(sig);
  sz_view_set_graph_n(view, "View.bindText", 0, 1, sz_view_graph_handle());
  return view;
}

static int live_still_desktop(void) { return sz_embedder_alive(); }

static int live_still_mobile(void) { return sz_mobile_alive(); }

static int live_still_watch(void) { return 1; }

#ifdef __EMSCRIPTEN__
static SzUiSession *web_live_session;

static void web_live_frame(void) {
  SzUiSession *session = web_live_session;
  if (!session || !sz_ui_session_alive(session)) {
    emscripten_cancel_main_loop();
    sz_web_stop();
    web_live_session = NULL;
    return;
  }
  /* Present one pump at each browser frame boundary. */
  if (sz_ui_session_needs_paint(session)) {
    if (!sz_ui_pump_sync(session)) {
      if (!sz_ui_session_alive(session)) {
        emscripten_cancel_main_loop();
        sz_web_stop();
        web_live_session = NULL;
        return;
      }
      sz_panic("Ui.run live pump failed");
    }
  }
  if (!sz_ui_session_needs_paint(session))
    sz_web_loop_pause();
}
#endif

/* --- Ui.run -------------------------------------------------------------- */

typedef struct {
  SzUiRebuildFn rebuild;
  const char *schema;
} RebuildFnCell;

typedef struct {
  SzUiSession *session;
  int (*still)(void);
  int64_t frames;
  int64_t limit;
  int closing;
} RunCell;

static void *new_run(void *env) {
  RunCell *run = (RunCell *)sz_rc_alloc(sizeof *run, SZ_RC_BOX);
  memset(run, 0, sizeof *run);
  SzPair *owner = sz_pair_new(env, run);
  sz_release(run);
  return owner;
}

static void *thunk_run_rebuild(void *env) {
  SzPair *owner = env;
  SzPair *pack = owner->left;
  RunCell *run = owner->right;
  RebuildFnCell *cell = pack ? (RebuildFnCell *)pack->right : NULL;
  void *capture = pack ? pack->left : NULL;
  SzUiRebuildFn rebuild = cell ? cell->rebuild : NULL;
  SzUiConfig cfg;
  SzUiSession *session;
  SzView *root;
  const char *stamp;
  int inject_text = 0;

  fill_cfg(&cfg, 0, 0);

  if (!rebuild)
    sz_panic("Ui.run rebuild missing");
  root = rebuild(capture);
  if (!root)
    sz_panic("Ui.run rebuild returned null");

  session = sz_ui_mount(&cfg, root);
  if (!session)
    sz_panic("Ui.run mount failed");
  run->session = session;
  sz_ui_session_take_root(session);
  sz_ui_session_set_rebuild(session, rebuild, capture, cell->schema);
  stamp = getenv("SCUZZ_UI_RELOAD_STAMP");
  if (stamp && stamp[0])
    sz_ui_session_watch(session, stamp);
  {
    const char *dump = getenv("SCUZZ_UI_DEBUG_DUMP");
    if (dump && dump[0])
      sz_ui_session_set_debug_dump(session, dump);
  }
  {
    const char *inject = getenv("SCUZZ_UI_INJECT");
    if (inject && inject[0])
      sz_ui_session_set_inject(session, inject);
  }
  {
    const char *record = getenv("SCUZZ_UI_RECORD");
    if (record && record[0])
      sz_ui_session_set_record(session, record);
  }

#ifdef __EMSCRIPTEN__
  sz_web_start(session);
#endif
  if (!sz_ui_pump_sync(session))
    sz_panic("Ui.run pump failed");
  sz_testrt_session_baseline_snapshot();
  sz_signal_session_push();

  {
    const char *script = getenv("SCUZZ_UI_SCRIPT");
    if (script && script[0])
      sz_ui_script_start_file(session, script);
  }

  if (getenv("SCUZZ_UI_TAP")) {
    const char *seed = getenv("SCUZZ_UI_TEXT");
    if (seed && seed[0]) {
      SzInputEvent ev;
      memset(&ev, 0, sizeof(ev));
      ev.kind = SZ_INPUT_TEXT;
      ev.text = seed;
      if (!sz_ui_inject_sync(session, &ev))
        sz_panic("Ui.run text inject failed");
      inject_text = 1;
    }
    sz_ui_scripted_button_tap(session, inject_text);
  }

#ifdef __EMSCRIPTEN__
  web_live_session = session;
  sz_web_live_loop(web_live_frame);
  /* Keep the session mounted. The rAF loop owns it after main returns. */
  return NULL;
#endif
  run->session = session;
  if (cfg.kind == SZ_UI_RUNTIME_DESKTOP && sz_embedder_available())
    run->still = live_still_desktop;
  else if (stamp && stamp[0])
    run->still = live_still_watch;
  else if (cfg.kind == SZ_UI_RUNTIME_MOBILE && sz_mobile_available())
    run->still = live_still_mobile;
  else if (cfg.kind == SZ_UI_RUNTIME_HEADLESS && getenv("SCUZZ_UI_SERVE"))
    /* Daemon headless: pump until a quit op or signal. scuzz run sets
     * SCUZZ_UI_SERVE only without --exec, so fuzz and batch stay one-shot. */
    run->still = live_still_watch;
  const char *limit = getenv("SCUZZ_LIVE_FRAMES");
  run->limit = limit ? atoll(limit) : 0;
  return NULL;
}

static void *finish_run(void *env) {
  RunCell *run = env;
  if (!run || !run->session) return NULL;
  sz_io_ui_reap();
  if (sz_ui_session_alive(run->session)) sz_ui_pump_sync(run->session);
  if (sz_testrt_oracles_armed() &&
      sz_ui_quiesce(run->session) == SZ_QUIESCE_BUDGET_TRIPPED)
    sz_panic("quiesce budget tripped (64 pumps): timeline not settled");
  sz_ui_session_finish(run->session);
  sz_ui_unmount(run->session);
  run->session = NULL;
  /* The tree is gone. Record a trailing effect, then put signal values back. */
  sz_property_session_flush();
  sz_signal_session_pop();
  sz_testrt_session_baseline_check();
  return NULL;
}

static SzIo *pump_run(void *unused, void *env) {
  (void)unused;
  RunCell *run = env;
  sz_io_ui_reap();
  /* Previous input: fibers ran during the yield. Paint their result. */
  if (sz_ui_script_pump_pending() && sz_ui_session_alive(run->session) &&
      !sz_ui_pump_sync(run->session))
    sz_panic("Ui.run script pump failed");
  int scripted = sz_ui_script_step(run->session);
  /* Pump this input before other fibers run. */
  if (scripted && sz_ui_script_pump_pending() &&
      sz_ui_session_alive(run->session) &&
      !sz_ui_pump_sync(run->session))
    sz_panic("Ui.run script pump failed");
  int alive = sz_ui_session_alive(run->session);
  if (!alive || (run->still && (!run->still() ||
                    (run->limit > 0 && run->frames >= run->limit)))) {
    if (!run->closing) sz_io_ui_cancel();
    run->closing = 1;
  }
  if ((run->closing || !run->still) && !sz_io_ui_pending() && !scripted &&
      !sz_ui_script_pending())
    return sz_io_pure(NULL);
  if (alive && !run->closing && !scripted) {
    if (!sz_ui_pump_sync(run->session) && sz_ui_session_alive(run->session))
      sz_panic("Ui.run live pump failed");
    run->frames++;
  }
  SzIo *sleep = sz_io_sleep_ms(scripted || sz_ui_script_pending()
                                   ? 0
                                   : run->still ? 16 : 1);
  SzIo *next = sz_io_flatmap(sleep, pump_run, run);
  sz_release(sleep);
  return next;
}

static void *cancel_handlers(void *env) {
  (void)env;
  sz_io_ui_cancel();
  return NULL;
}
static SzIo *finish_handlers(void *unused, void *env) {
  (void)unused;
  if (!sz_io_ui_pending()) return sz_io_delay(finish_run, env);
  SzIo *sleep = sz_io_sleep_ms(1);
  SzIo *next = sz_io_flatmap(sleep, finish_handlers, env);
  sz_release(sleep);
  return next;
}

static SzIo *mounted_run(void *value, void *env) {
  (void)env;
#ifdef __EMSCRIPTEN__
  return sz_io_delay(thunk_run_rebuild, value);
#else
  SzPair *owner = value;
  RunCell *run = owner->right;
  SzIo *mount = sz_io_delay(thunk_run_rebuild, owner);
  SzIo *inner = sz_io_flatmap(mount, pump_run, run);
  sz_release(mount);
  SzIo *cancel = sz_io_delay(cancel_handlers, run);
  SzIo *finish = sz_io_flatmap(cancel, finish_handlers, run);
  sz_release(cancel);
  SzIo *io = sz_io_ensure(inner, finish);
  sz_release(inner);
  sz_release(finish);
  return io;
#endif
}

SzIo *sz_ui_run_rebuild(SzUiRebuildFn fn, void *env, const char *schema) {
  RebuildFnCell *cell = (RebuildFnCell *)sz_rc_alloc(sizeof(RebuildFnCell), SZ_RC_BOX);
  cell->rebuild = fn;
  cell->schema = schema;
  SzPair *pack = sz_pair_new(env, cell);
  sz_release(cell);
  SzIo *mount = sz_io_delay(new_run, pack);
  sz_release(pack);
  SzIo *io = sz_io_flatmap(mount, mounted_run, NULL);
  sz_release(mount);
  return io;
}

SzView *sz_lang_view_code(SzString *text) {
  SzView *view = sz_view_code(sz_string_cstr(text));
  sz_view_set_graph_n(view, "View.code", 0, 1, sz_view_graph_string(text));
  return view;
}

SzView *sz_lang_view_heading(int64_t level, SzView *child) {
  SzView *view;
  if (level < 1 || level > 6) sz_panic("Heading level must be 1 through 6");
  view = sz_view_heading((int)level, child);
  sz_view_set_graph_n(view, "View.heading", 0, 2, sz_view_graph_i64(level),
                      sz_view_graph_view(child));
  return view;
}

SzView *sz_lang_view_adaptive(int64_t min_width, SzView *compact, SzView *wide) {
  SzView *view = sz_view_adaptive(min_width, compact, wide);
  sz_view_set_graph_n(view, "View.adaptive", 0, 3, sz_view_graph_i64(min_width),
                      sz_view_graph_view(compact), sz_view_graph_view(wide));
  return view;
}

SzView *sz_lang_view_virtual_list(int64_t row_height, SzSignalList *items,
                                  SzViewKeyFn key, void *key_env,
                                  SzViewRowFn render, void *render_env) {
  SzView *view = sz_view_virtual_list(row_height, items, key, key_env, render, render_env);
  sz_view_set_graph_n(view, "View.virtualList", 0, 4, sz_view_graph_i64(row_height),
                      sz_view_graph_handle(), sz_view_graph_handle(),
                      sz_view_graph_handle());
  return view;
}

SzView *sz_lang_view_measured_list(int64_t estimate, SzSignalList *items,
                                  SzViewKeyFn key, void *key_env,
                                  SzViewRowFn render, void *render_env) {
  SzView *view = sz_view_measured_list(estimate, items, key, key_env, render, render_env);
  sz_view_set_graph_n(view, "View.measuredList", 0, 4, sz_view_graph_i64(estimate),
                      sz_view_graph_handle(), sz_view_graph_handle(),
                      sz_view_graph_handle());
  return view;
}
