#define _POSIX_C_SOURCE 200809L
#include "scuzz_rt.h"
#include "rt_util.h"

#include <stdlib.h>
#include <string.h>

/* Store keeps private keys in `.scuzz/store.json` and shared workspace keys in
 * the SCUZZ_OS_SHARED_STORE file or `.scuzz/os/shared-store.json`.
 * All file IO goes through Fs. */

static SzString *store_path(void) { return sz_string_from_cstr(".scuzz/store.json"); }

static SzString *shared_store_path(void) {
  if (!sz_testrt_fs_is_fake()) {
    const char *configured = getenv("SCUZZ_OS_SHARED_STORE");
    if (configured && configured[0])
      return sz_string_from_cstr(configured);
  }
  return sz_string_from_cstr(".scuzz/os/shared-store.json");
}

static SzString *store_dir_of(SzString *path) {
  const char *s = sz_string_cstr(path);
  const char *slash = strrchr(s, '/');
  if (!slash || slash == s)
    return sz_string_from_cstr(".");
  return sz_string_from_bytes(s, (size_t)(slash - s));
}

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
  SzString *path = (SzString *)env;
  int64_t hit = sz_unbox_i64(value);
  sz_release(value);
  if (hit == 0)
    return pure_drop(sz_json_empty_obj());
  return fm_drop(sz_fs_read(path), store_after_read, NULL);
}

static SzIo *store_load(SzString *path) {
  return fm_drop(sz_fs_exists(path), store_after_exists, path);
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

static SzIo *store_get_at(SzString *path, SzString *key) {
  return fm_drop(store_load(path), store_get_loaded, key);
}

SzIo *sz_store_get(SzString *key) {
  SzString *path;
  SzIo *io;
  if (!store_key_ok(key))
    return store_fail_key();
  path = store_path();
  io = store_get_at(path, key);
  sz_release(path);
  return io;
}

SzIo *sz_store_get_shared(SzString *key) {
  SzString *path;
  SzIo *io;
  if (!store_key_ok(key))
    return store_fail_key();
  path = shared_store_path();
  io = store_get_at(path, key);
  sz_release(path);
  return io;
}

static SzIo *store_after_mkdirs(void *value, void *env) {
  sz_release(value);
  sz_retain(env);
  return (SzIo *)env;
}

static SzIo *store_write_obj(SzString *path, SzAdt *obj) {
  SzAdt *printed;
  SzString *text;
  SzString *dir;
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
  dir = store_dir_of(path);
  mkdirs = sz_fs_mkdirs(dir);
  write = sz_fs_write(path, text);
  sz_release(dir);
  sz_release(text);
  {
    SzIo *io = fm_drop(mkdirs, store_after_mkdirs, write);
    sz_release(write);
    return io;
  }
}

static SzIo *store_set_loaded(void *value, void *env) {
  SzAdt *obj = (SzAdt *)value;
  SzPair *outer = (SzPair *)env;
  SzString *path = (SzString *)sz_pair_left(outer);
  SzPair *pack = (SzPair *)sz_pair_right(outer);
  SzString *key = (SzString *)sz_pair_left(pack);
  SzString *val = (SzString *)sz_pair_right(pack);
  SzAdt *cell = sz_json_text(val);
  SzAdt *next = sz_json_set(obj, key, cell);
  SzIo *io;
  sz_release(cell);
  sz_release(obj);
  io = store_write_obj(path, next);
  sz_release(next);
  return io;
}

static SzIo *store_set_at(SzString *path, SzString *key, SzString *value) {
  SzPair *pack;
  SzPair *outer;
  SzIo *io;
  if (!value)
    value = sz_string_from_cstr("");
  else
    sz_retain(value);
  pack = sz_pair_new(key, value);
  sz_release(value);
  outer = sz_pair_new(path, pack);
  sz_release(pack);
  io = fm_drop(store_load(path), store_set_loaded, outer);
  sz_release(outer);
  return io;
}

static SzIo *store_set_common(SzString *key, SzString *value, int is_shared) {
  SzString *path;
  SzIo *io;
  if (!store_key_ok(key))
    return store_fail_key();
  path = is_shared ? shared_store_path() : store_path();
  io = store_set_at(path, key, value);
  sz_release(path);
  return io;
}

SzIo *sz_store_set(SzString *key, SzString *value) {
  return store_set_common(key, value, 0);
}

SzIo *sz_store_set_shared(SzString *key, SzString *value) {
  return store_set_common(key, value, 1);
}

static SzIo *store_delete_loaded(void *value, void *env) {
  SzAdt *obj = (SzAdt *)value;
  SzPair *pair = (SzPair *)env;
  SzString *path = (SzString *)sz_pair_left(pair);
  SzString *key = (SzString *)sz_pair_right(pair);
  SzAdt *next = sz_json_remove(obj, key);
  SzIo *io;
  sz_release(obj);
  io = store_write_obj(path, next);
  sz_release(next);
  return io;
}

static SzIo *store_delete_common(SzString *key, int is_shared) {
  SzString *path;
  SzPair *pair;
  SzIo *io;
  if (!store_key_ok(key))
    return store_fail_key();
  path = is_shared ? shared_store_path() : store_path();
  pair = sz_pair_new(path, key);
  io = fm_drop(store_load(path), store_delete_loaded, pair);
  sz_release(pair);
  sz_release(path);
  return io;
}

SzIo *sz_store_delete(SzString *key) {
  return store_delete_common(key, 0);
}

SzIo *sz_store_delete_shared(SzString *key) {
  return store_delete_common(key, 1);
}
