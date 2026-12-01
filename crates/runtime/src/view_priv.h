#ifndef SCUZZ_VIEW_PRIV_H
#define SCUZZ_VIEW_PRIV_H

#include "scuzz_ui.h"

/* A signal dump reads the graph fields in this record. */

typedef struct SzEditHist {
  char *text;
  int caret;
  int sel_anchor;
} SzEditHist;

typedef struct SzVirtualItem {
  int64_t key;
  void *value;
  double height;
} SzVirtualItem;

typedef struct SzVirtualIndex {
  int64_t key;
  int index;
} SzVirtualIndex;

typedef struct SzVirtualRow {
  int64_t key;
  SzView *view;
  SzSignal *item;
  SzSignalScope *scope;
  int index;
} SzVirtualRow;

struct SzView {
  SzViewKind kind;
  uintptr_t id;
  SzView *parent;
  SzView **children;
  int child_count;
  int child_cap;
  SzRect frame;
  int interactive; /* participates in hit-test */
  int inline_action, action_text;
  SzRect *action_boxes;
  int action_count, action_capacity;
  int focused;
  uintptr_t focus_id;
  uintptr_t modal_id, modal_return_id;
  uintptr_t return_focus_id;
  int modal_active;
  int split_restore;
  int pressed;

  /* common / kind-specific */
  char *text;
  char *prefix;
  char *placeholder;
  char *route_id;
  char *copy_text;
  int copy_pending;
  int heading_level;
  SzSignalInt *sig_int;
  /* Nonzero mode means this progress indicator has no numeric value. */
  SzSignalInt *progress_mode;
  SzSignalStr *sig_str;
  SzViewTapFn on_tap;
  void *tap_env;
  uint32_t bg_argb;
  uint32_t fg_argb;
  SzImage *image;
  SzText *styled;
  SzTheme palette;
  SzTheme layout_theme;
  int img_w;
  int img_h;
  int grid_min_width;
  int adaptive_min_width;
  int adaptive_selected;
  int64_t flex_weight;
  char glyph;
  double scroll_y;
  double scroll_x;
  int scroll_h; /* 1 = pan x (View.scrollH); 0 = pan y */
  float pref_h; /* >0 overrides natural height when set */
  SzView *scroll_child; /* owned as sole child for SCROLL */

  /* a11y */
  SzA11yRole a11y_role;
  char *a11y_label;

  /* showWhen: when show_when_sig != NULL, visible iff signal == show_when_value */
  SzSignalInt *show_when_sig;
  int64_t show_when_value;
  /* Constructor graph for signal dumps. kind is a literal. */
  const char *graph_kind;
  SzList *graph_args;
  int graph_child_mode;
  SzList *graph_show;

  /* Reactive list content retains the last list cell. */
  SzSignalList *each_sig;
  SzList *each_seen; /* last synced list (retained; sentinel 1 = never synced) */
  SzViewEachFn each_fn;
  void *each_env;
  SzViewKeyFn virtual_key;
  void *virtual_key_env;
  SzViewRowFn virtual_render;
  int virtual_height;
  int virtual_count;
  int virtual_measured;
  double *virtual_heights;
  float virtual_measure_width;
  SzTheme virtual_measure_theme;
  float virtual_measure_font;
  float virtual_measure_gap;
  int virtual_measure_lines;
  int virtual_measure_ellipsis;
  SzVirtualItem *virtual_items;
  SzVirtualIndex *virtual_index;
  SzVirtualRow *virtual_rows;
  int virtual_row_count;

  /* View.align: 0=start, 1=center, 2=end on each axis. */
  int align_x;
  int align_y;
  /* View.positioned: offset from Stack origin. */
  int pos_x;
  int pos_y;
  /* View.padding: uniform inset. */
  int pad;
  /* View.radio: value written into sig_int on tap. */
  int64_t radio_value;
  int64_t range_minimum, range_maximum, range_step;
  /* TextField / editor caret: byte offset into the live string (UTF-8 snapped). */
  int caret;
  /* TextField / editor selection anchor (UTF-8 snapped). Collapsed when equal to caret. */
  int sel_anchor;
  /* TextField caret edge affinity: 0=downstream (leading), 1=upstream (trailing). */
  int caret_affinity;
  /* IME compose preview. Not in the committed SignalStr until commit. */
  char *preedit;
  SzEditHist *undo;
  int undo_n;
  int undo_cap;
  SzEditHist *redo;
  int redo_n;
  int redo_cap;
  int *diag_line;
  int *diag_sev;
  int diag_n;
  /* LSP semantic tokens: decoded (line, col, length, type), 0-based. */
  int *tok_line;
  int *tok_col;
  int *tok_len;
  int *tok_ty;
  int tok_n;
  /* LSP inlay hints: 0-based line/col plus a copied label. */
  int *inlay_line;
  int *inlay_col;
  char **inlay_label;
  int inlay_n;
  /* LSP folding ranges: 0-based start/end. closed is 1 when interior is hidden. */
  int *fold_start;
  int *fold_end;
  int *fold_closed;
  int fold_n;
  /* Tooltip input and popup bounds use the shared layout. */
  int hover, tooltip_open, tooltip_dismissed, tooltip_lines;
  int hover_position_set;
  float hover_x, hover_y;
  SzRect tooltip_frame;
  float viewport_w, viewport_h;

  char **select_labels;
  int select_count, select_open, select_active, select_first, select_reveal_pending;
  int64_t select_observed;
  uintptr_t select_option_base;
  char select_search[128];
  int select_search_bytes;
  int64_t select_search_time;
  char *select_query;
  char *select_seen_text;
  int select_editing;
  int select_typed;
  int64_t input_time;

  /* Pump-counted motion. 0 is quiet. The step is motion_left. */
  int animation_value, animation_from, animation_target;
  SzSignalInt *animation_axis2_signal;
  int animation_axis2, animation_from_axis2, animation_target_axis2;
  float content_w, content_h, content_from_w, content_from_h;
  float content_target_w, content_target_h;
  int animation_step, animation_duration, animation_ready;
  int motion_reduced, motion_paused, motion_suppressed;
  int motion;
  int motion_left;
  /* 1 after this step has been painted. The next pump drops it. */
  int motion_painted;
  /* Bit 0: this node has been observed. Bit 1: it was hidden. */
  int motion_flags;
  /* View.tabs: 1 after the first paint records the selection. */
  int tab_ready;
  int64_t tab_sel;
};

/* An empty list has no cell. This marker dumps as []. */
extern const uintptr_t sz_view_empty_graph_list;

#endif
