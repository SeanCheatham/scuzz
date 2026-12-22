#define _POSIX_C_SOURCE 200809L
#include "scuzz_rt.h"
#include "rt_util.h"

#include <string.h>

/* Store keeps string keys in `.scuzz/store.json`. All file IO goes through Fs. */

static SzString *store_dir(void) { return sz_string_from_cstr(".scuzz"); }

static SzString *store_path(void) { return sz_string_from_cstr(".scuzz/store.json"); }

static int store_key_ok(SzString *key) {
  return key && sz_string_len(key) > 0;
}

static SzIo *store_fail_key(void) { return sz_io_fail_cstr("Store: empty key"); }

static SzAdt *store_parse_obj(SzString *text) {
  SzAdt *parsed;
  SzAdt *obj;
  if (!text)
    return NULL;
  parsed = sz_json_parse(text);
  if (!parsed || sz_adt_tag(parsed) != 1) {
    sz_release(parsed);
    return NULL;
  }
  obj = (SzAdt *)sz_adt_payload(parsed);
  if (!obj || !sz_json_is_obj(obj)) {
    sz_release(parsed);
    return NULL;
  }
  sz_retain(obj);
  sz_release(parsed);
  return obj;
}

static SzIo *store_after_read(void *value, void *env) {
  SzString *text = (SzString *)value;
  SzAdt *obj = store_parse_obj(text);
  (void)env;
  sz_release(text);
  if (!obj)
    return sz_io_fail_cstr("Store: invalid store file");
  return pure_drop(obj);
}

static SzIo *store_after_exists(void *value, void *env) {
  SzString *path;
  int64_t hit = sz_unbox_i64(value);
  (void)env;
  sz_release(value);
  if (hit == 0)
    return pure_drop(sz_json_empty_obj());
  path = store_path();
  {
    SzIo *io = fm_drop(sz_fs_read(path), store_after_read, NULL);
    sz_release(path);
    return io;
  }
}

static SzIo *store_load(void) {
  SzString *path = store_path();
  SzIo *io = fm_drop(sz_fs_exists(path), store_after_exists, NULL);
  sz_release(path);
  return io;
}

static SzIo *store_get_loaded(void *value, void *env) {
  SzAdt *obj = (SzAdt *)value;
  SzString *key = (SzString *)env;
  SzString *dflt = sz_string_from_cstr("");
  SzString *got = sz_json_get_str(obj, key, dflt);
  sz_release(dflt);
  sz_release(obj);
  return pure_drop(got);
}

SzIo *sz_store_get(SzString *key) {
  if (!store_key_ok(key))
    return store_fail_key();
  return fm_drop(store_load(), store_get_loaded, key);
}

static SzIo *store_after_mkdirs(void *value, void *env) {
  sz_release(value);
  sz_retain(env);
  return (SzIo *)env;
}

static SzIo *store_write_obj(SzAdt *obj) {
  SzAdt *printed;
  SzString *text;
  SzString *dir;
  SzString *path;
  SzIo *mkdirs;
  SzIo *write;
  if (!obj)
    return sz_io_fail_cstr("Store: invalid store file");
  printed = sz_json_stringify(obj);
  if (!printed || sz_adt_tag(printed) != 1) {
    sz_release(printed);
    return sz_io_fail_cstr("Store: invalid store file");
  }
  text = (SzString *)sz_adt_payload(printed);
  sz_retain(text);
  sz_release(printed);
  dir = store_dir();
  path = store_path();
  mkdirs = sz_fs_mkdirs(dir);
  write = sz_fs_write(path, text);
  sz_release(dir);
  sz_release(path);
  sz_release(text);
  {
    SzIo *io = fm_drop(mkdirs, store_after_mkdirs, write);
    sz_release(write);
    return io;
  }
}

static SzIo *store_set_loaded(void *value, void *env) {
  SzAdt *obj = (SzAdt *)value;
  SzPair *pack = (SzPair *)env;
  SzString *key = (SzString *)sz_pair_left(pack);
  SzString *val = (SzString *)sz_pair_right(pack);
  SzAdt *cell = sz_json_text(val);
  SzAdt *next = sz_json_set(obj, key, cell);
  SzIo *io;
  sz_release(cell);
  sz_release(obj);
  io = store_write_obj(next);
  sz_release(next);
  return io;
}

SzIo *sz_store_set(SzString *key, SzString *value) {
  SzPair *pack;
  SzIo *io;
  if (!store_key_ok(key))
    return store_fail_key();
  if (!value)
    value = sz_string_from_cstr("");
  else
    sz_retain(value);
  pack = sz_pair_new(key, value);
  sz_release(value);
  io = fm_drop(store_load(), store_set_loaded, pack);
  sz_release(pack);
  return io;
}

static SzIo *store_delete_loaded(void *value, void *env) {
  SzAdt *obj = (SzAdt *)value;
  SzString *key = (SzString *)env;
  SzAdt *next = sz_json_remove(obj, key);
  SzIo *io;
  sz_release(obj);
  io = store_write_obj(next);
  sz_release(next);
  return io;
}

SzIo *sz_store_delete(SzString *key) {
  if (!store_key_ok(key))
    return store_fail_key();
  return fm_drop(store_load(), store_delete_loaded, key);
}
