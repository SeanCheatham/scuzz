#define _POSIX_C_SOURCE 200809L
#include "scuzz_rt.h"
#include "rt_util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

typedef struct StoreKv {
  SzString *k;
  SzString *v;
} StoreKv;

static SzString *store_json_value_text(SzAdt *j) {
  if (sz_json_is_str(j)) {
    SzString *d = sz_string_from_cstr("");
    SzString *s = sz_json_str_or(j, d);
    sz_release(d);
    return s;
  }
  {
    SzAdt *printed = sz_json_stringify(j);
    SzString *out;
    if (!printed || sz_adt_tag(printed) != 1) {
      sz_release(printed);
      return sz_string_from_cstr("");
    }
    out = (SzString *)sz_adt_payload(printed);
    sz_retain(out);
    sz_release(printed);
    return out;
  }
}

static SzIo *store_list_loaded(void *value, void *env) {
  SzAdt *obj = (SzAdt *)value;
  SzList *plist = sz_json_pairs(obj);
  int64_t n = sz_list_len(plist);
  StoreKv *arr;
  SzList *cur;
  SzList *out = sz_list_nil();
  int64_t i;
  (void)env;
  if (n < 0)
    n = 0;
  arr = (StoreKv *)sz_alloc((size_t)(n > 0 ? n : 1) * sizeof(StoreKv));
  cur = plist;
  for (i = 0; i < n && !sz_list_is_empty(cur); i++) {
    SzPair *pr = (SzPair *)sz_list_head(cur);
    SzString *k = (SzString *)sz_pair_left(pr);
    sz_retain(k);
    arr[i].k = k;
    arr[i].v = store_json_value_text((SzAdt *)sz_pair_right(pr));
    cur = sz_list_tail(cur);
  }
  for (i = 1; i < n; i++) {
    StoreKv tmp = arr[i];
    int64_t j = i - 1;
    while (j >= 0 &&
           strcmp(sz_string_cstr(arr[j].k), sz_string_cstr(tmp.k)) > 0) {
      arr[j + 1] = arr[j];
      j--;
    }
    arr[j + 1] = tmp;
  }
  for (i = n - 1; i >= 0; i--) {
    SzPair *pair = sz_pair_new(arr[i].k, arr[i].v);
    SzList *next = sz_list_cons(pair, out);
    sz_release(pair);
    sz_release(out);
    out = next;
  }
  for (i = 0; i < n; i++) {
    sz_release(arr[i].k);
    sz_release(arr[i].v);
  }
  sz_free(arr);
  sz_release(plist);
  sz_release(obj);
  return pure_drop(out);
}

SzIo *sz_store_list_shared(void) {
  SzString *path = shared_store_path();
  SzIo *io = fm_drop(store_load(path), store_list_loaded, NULL);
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

/* Shared Store read-modify-write runs under one sidecar lock file per path.
 * The sidecar is never unlinked: unlinking a lock file lets two processes lock
 * different inodes. Live runs take both a process-local busy flag and a POSIX
 * fcntl write lock with non-blocking sleep retries so fibers never block.
 * Simulation uses fake FS and skips locking. */
static volatile int store_lock_busy = 0;

static SzString *store_lock_path_of(SzString *path) {
  const char *s = sz_string_cstr(path);
  size_t n = strlen(s);
  const char suffix[] = ".lock";
  char *buf = (char *)sz_alloc(n + sizeof(suffix) + 1);
  SzString *out;
  memcpy(buf, s, n);
  memcpy(buf + n, suffix, sizeof(suffix));
  out = sz_string_from_bytes(buf, n + sizeof(suffix) - 1);
  sz_free(buf);
  return out;
}

/* pack = (lock_path, (inner_io, attempt_box)) */
static SzPair *store_lock_pack(SzString *lock_path, SzIo *inner, int64_t attempt) {
  void *box = sz_box_i64(attempt);
  SzPair *tail = sz_pair_new(inner, box);
  SzPair *pack;
  sz_release(box);
  pack = sz_pair_new(lock_path, tail);
  sz_release(tail);
  return pack;
}

static void *store_lock_try_thunk(void *env) {
  SzPair *pack = (SzPair *)env;
  SzString *lock_path = (SzString *)sz_pair_left(pack);
  int fd;
  struct flock fl;
  if (__sync_lock_test_and_set(&store_lock_busy, 1))
    return sz_box_i64(-2);
  fd = open(sz_string_cstr(lock_path), O_CREAT | O_RDWR, 0600);
  if (fd < 0) {
    __sync_lock_release(&store_lock_busy);
    return sz_box_i64(-1);
  }
  memset(&fl, 0, sizeof(fl));
  fl.l_type = F_WRLCK;
  fl.l_whence = SEEK_SET;
  fl.l_start = 0;
  fl.l_len = 1;
  if (fcntl(fd, F_SETLK, &fl) == 0)
    return sz_box_i64(fd);
  {
    int err = errno;
    close(fd);
    __sync_lock_release(&store_lock_busy);
    return sz_box_i64((err == EACCES || err == EAGAIN) ? -2 : -1);
  }
}

static void *store_lock_release_thunk(void *env) {
  int fd = (int)sz_unbox_i64(env);
  if (fd >= 0)
    close(fd);
  __sync_lock_release(&store_lock_busy);
  return NULL;
}

static SzIo *store_lock_after_try(void *value, void *env);

static SzIo *store_lock_start_try(SzPair *pack) {
  SzIo *d = sz_io_delay(store_lock_try_thunk, pack);
  return fm_drop(d, store_lock_after_try, pack);
}

static SzIo *store_lock_after_sleep(void *value, void *env) {
  sz_release(value);
  return store_lock_start_try((SzPair *)env);
}

static SzIo *store_lock_after_try(void *value, void *env) {
  SzPair *pack = (SzPair *)env;
  SzString *lock_path = (SzString *)sz_pair_left(pack);
  SzPair *tail = (SzPair *)sz_pair_right(pack);
  SzIo *inner = (SzIo *)sz_pair_left(tail);
  int64_t attempt = sz_unbox_i64(sz_pair_right(tail));
  int64_t res = sz_unbox_i64(value);
  sz_release(value);
  if (res == -2) {
    SzPair *pack2;
    SzIo *io;
    if (attempt >= 400)
      return sz_io_fail_cstr("Store: lock acquire timeout");
    pack2 = store_lock_pack(lock_path, inner, attempt + 1);
    io = fm_drop(sz_io_sleep_ms(15), store_lock_after_sleep, pack2);
    sz_release(pack2);
    return io;
  }
  if (res < 0)
    return sz_io_fail_cstr("Store: lock acquire failed");
  {
    void *fd_box = sz_box_i64(res);
    SzIo *fin = sz_io_delay(store_lock_release_thunk, fd_box);
    SzIo *ens;
    sz_release(fd_box);
    ens = sz_io_ensure(inner, fin);
    sz_release(fin);
    return ens;
  }
}

static SzIo *store_lock_after_mkdir(void *value, void *env) {
  sz_release(value);
  return store_lock_start_try((SzPair *)env);
}

static SzIo *store_with_shared_lock(SzString *path, SzIo *inner) {
  SzString *lock_path;
  SzString *dir;
  SzIo *mkdirs;
  SzPair *pack;
  SzIo *io;
  if (sz_testrt_fs_is_fake())
    return inner;
  lock_path = store_lock_path_of(path);
  dir = store_dir_of(lock_path);
  mkdirs = sz_fs_mkdirs(dir);
  pack = store_lock_pack(lock_path, inner, 0);
  io = fm_drop(mkdirs, store_lock_after_mkdir, pack);
  sz_release(pack);
  sz_release(lock_path);
  sz_release(dir);
  sz_release(inner);
  return io;
}

/* env pack = (path, (key, itemJson)); runs inside the shared lock. */
static SzIo *store_append_loaded(void *value, void *env) {
  SzAdt *obj = (SzAdt *)value;
  SzPair *outer = (SzPair *)env;
  SzPair *innerPair = (SzPair *)sz_pair_right(outer);
  SzString *path = (SzString *)sz_pair_left(outer);
  SzString *key = (SzString *)sz_pair_left(innerPair);
  SzString *itemRaw = (SzString *)sz_pair_right(innerPair);
  SzString *empty = sz_string_from_cstr("");
  SzString *raw = sz_json_get_str(obj, key, empty);
  SzAdt *parsedRaw = sz_json_parse(raw);
  SzAdt *parsedItem = sz_json_parse(itemRaw);
  SzAdt *itemVal;
  SzAdt *nextArr;
  SzAdt *printed;
  SzString *outText;
  SzAdt *cell;
  SzAdt *nextObj;
  SzIo *io;

  if (parsedItem && sz_adt_tag(parsedItem) == 1) {
    itemVal = (SzAdt *)sz_adt_payload(parsedItem);
    sz_retain(itemVal);
  } else {
    itemVal = sz_json_text(itemRaw);
  }

  if (parsedRaw && sz_adt_tag(parsedRaw) == 1 &&
      sz_json_is_arr((SzAdt *)sz_adt_payload(parsedRaw))) {
    SzAdt *baseArr = (SzAdt *)sz_adt_payload(parsedRaw);
    sz_retain(baseArr);
    nextArr = sz_json_append(baseArr, itemVal);
    sz_release(baseArr);
  } else {
    nextArr = sz_json_append(obj, itemVal);
  }
  sz_release(itemVal);

  printed = sz_json_stringify(nextArr);
  sz_release(nextArr);
  if (!printed || sz_adt_tag(printed) != 1) {
    sz_release(printed);
    sz_release(parsedRaw);
    sz_release(parsedItem);
    sz_release(raw);
    sz_release(empty);
    sz_release(obj);
    return sz_io_fail_cstr("Store: shared append encode failed");
  }
  outText = (SzString *)sz_adt_payload(printed);
  sz_retain(outText);
  sz_release(printed);
  cell = sz_json_text(outText);
  sz_release(outText);
  nextObj = sz_json_set(obj, key, cell);
  sz_release(cell);
  sz_release(obj);
  sz_release(raw);
  sz_release(empty);
  sz_release(parsedRaw);
  sz_release(parsedItem);
  io = store_write_obj(path, nextObj);
  sz_release(nextObj);
  return io;
}

static SzIo *store_append_at(SzString *path, SzString *key, SzString *itemJson) {
  SzPair *innerPair = sz_pair_new(key, itemJson);
  SzPair *outer = sz_pair_new(path, innerPair);
  SzIo *io = fm_drop(store_load(path), store_append_loaded, outer);
  sz_release(outer);
  sz_release(innerPair);
  return io;
}

SzIo *sz_store_append_shared(SzString *key, SzString *itemJson) {
  SzString *path;
  SzIo *io;
  if (!store_key_ok(key))
    return store_fail_key();
  if (!itemJson)
    itemJson = sz_string_from_cstr("");
  else
    sz_retain(itemJson);
  path = shared_store_path();
  io = store_with_shared_lock(path, store_append_at(path, key, itemJson));
  sz_release(itemJson);
  sz_release(path);
  return io;
}

static SzIo *store_set_common(SzString *key, SzString *value, int is_shared) {
  SzString *path;
  SzIo *io;
  if (!store_key_ok(key))
    return store_fail_key();
  path = is_shared ? shared_store_path() : store_path();
  io = store_set_at(path, key, value);
  if (is_shared)
    io = store_with_shared_lock(path, io);
  sz_release(path);
  return io;
}

SzIo *sz_store_set(SzString *key, SzString *value) {
  return store_set_common(key, value, 0);
}

SzIo *sz_store_set_shared(SzString *key, SzString *value) {
  return store_set_common(key, value, 1);
}

SzIo *sz_store_replace_shared(SzString *jsonText) {
  SzAdt *obj;
  SzString *path;
  SzIo *io;
  obj = jsonText ? store_parse_obj(jsonText) : NULL;
  if (!obj)
    return sz_io_fail_cstr("Store.replaceShared needs a JSON object string");
  path = shared_store_path();
  io = store_write_obj(path, obj);
  sz_release(obj);
  io = store_with_shared_lock(path, io);
  sz_release(path);
  return io;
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
  if (is_shared)
    io = store_with_shared_lock(path, io);
  sz_release(path);
  return io;
}

SzIo *sz_store_delete(SzString *key) {
  return store_delete_common(key, 0);
}

SzIo *sz_store_delete_shared(SzString *key) {
  return store_delete_common(key, 1);
}
