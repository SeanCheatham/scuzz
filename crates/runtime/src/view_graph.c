#include "view_priv.h"

/* An empty list has no cell. This marker dumps as []. */
const uintptr_t sz_view_empty_graph_list = 1;

int sz_view_graph_is_empty_list(const void *value) {
  return value == (const void *)sz_view_empty_graph_list;
}

const char *sz_view_graph_kind(const SzView *view) {
  return view ? view->graph_kind : NULL;
}

int sz_view_graph_child_mode(const SzView *view) {
  return view ? view->graph_child_mode : 0;
}

const SzList *sz_view_graph_args(const SzView *view) {
  return view ? view->graph_args : NULL;
}

const SzList *sz_view_graph_show(const SzView *view) {
  return view ? view->graph_show : NULL;
}

int sz_view_child_count(const SzView *view) {
  return view ? view->child_count : 0;
}

const SzView *sz_view_child_at(const SzView *view, int index) {
  if (!view || index < 0 || index >= view->child_count)
    return NULL;
  return view->children[index];
}
