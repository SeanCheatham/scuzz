#ifndef SCUZZ_RT_UTIL_H
#define SCUZZ_RT_UTIL_H

#include "scuzz_rt.h"

#include <stdio.h>
#include <string.h>

static inline char *sz_strdup(const char *s) {
  size_t n;
  char *out;
  if (!s)
    s = "";
  n = strlen(s);
  out = (char *)sz_alloc(n + 1);
  memcpy(out, s, n + 1);
  return out;
}

/* Shared IO combinators: build the graph node, then drop the input refs. */
static inline SzIo *fm_drop(SzIo *inner, SzCont cont, void *env) {
  SzIo *io = sz_io_flatmap(inner, cont, env);
  sz_release(inner);
  return io;
}

/* The IO node retains the pair and both borrowed values. */
static inline SzIo *delay_pair(SzThunk thunk, void *left, void *right) {
  SzPair *pair = sz_pair_new(left, right);
  SzIo *io = sz_io_delay(thunk, pair);
  sz_release(pair);
  return io;
}

static inline SzIo *pure_drop(void *value) {
  SzIo *io = sz_io_pure(value);
  sz_release(value);
  return io;
}

static inline SzIo *fail_drop(SzError *err) {
  SzIo *io = sz_io_fail(err);
  sz_release(err);
  return io;
}

static inline void *rc_box_zero(size_t n) {
  void *p = sz_rc_alloc(n, SZ_RC_BOX);
  memset(p, 0, n);
  return p;
}

static inline SzIo *race_drop(SzIo *left, SzIo *right) {
  SzIo *io = sz_io_race(left, right);
  sz_release(left);
  sz_release(right);
  return io;
}

static inline SzString *pack_path(void *env) {
  SzPair *pack = (SzPair *)env;
  return pack ? (SzString *)pack->left : NULL;
}

/* Grow a C string buffer. Used by signal dump, a11y dump, and inject read. */
static inline void sz_dump_append(char **buf, size_t *len, size_t *cap,
                                  const char *s) {
  size_t n = strlen(s);
  if (n > SIZE_MAX - *len - 1)
    sz_panic("sz_dump_append: buffer size overflow");
  if (*len + n + 1 > *cap) {
    size_t ncap = *cap ? *cap : 256;
    char *nb;
    while (*len + n + 1 > ncap) {
      if (ncap > SIZE_MAX / 2)
        sz_panic("sz_dump_append: buffer size overflow");
      ncap *= 2;
    }
    nb = (char *)sz_alloc(ncap);
    if (*buf) {
      memcpy(nb, *buf, *len);
      sz_free(*buf);
    }
    *buf = nb;
    *cap = ncap;
  }
  memcpy(*buf + *len, s, n);
  *len += n;
  (*buf)[*len] = '\0';
}

/* JSON string body escaping for dumps: \\ \" \n \r \t, \u00xx below 0x20.
 * Escapes embedded NUL bytes and writes invalid UTF-8 bytes as \ufffd so
 * dumps of binary-backed strings stay valid UTF-8 JSON. */
static inline void sz_json_fputs_escaped_n(FILE *f, const char *s, size_t n) {
  size_t i = 0;
  if (!s)
    return;
  while (i < n) {
    unsigned char c = (unsigned char)s[i];
    if (c == '\\') {
      fputs("\\\\", f);
      i++;
    } else if (c == '"') {
      fputs("\\\"", f);
      i++;
    } else if (c == '\n') {
      fputs("\\n", f);
      i++;
    } else if (c == '\r') {
      fputs("\\r", f);
      i++;
    } else if (c == '\t') {
      fputs("\\t", f);
      i++;
    } else if (c < 0x20) {
      fprintf(f, "\\u%04x", c);
      i++;
    } else if (c < 0x80) {
      fputc((int)c, f);
      i++;
    } else {
      size_t len = 0;
      if (c >= 0xC2 && c <= 0xDF && i + 1 < n &&
          ((unsigned char)s[i + 1] & 0xC0) == 0x80) {
        len = 2;
      } else if (c >= 0xE0 && c <= 0xEF && i + 2 < n) {
        unsigned char b1 = (unsigned char)s[i + 1];
        unsigned char b2 = (unsigned char)s[i + 2];
        int b1ok = (c == 0xE0)   ? (b1 >= 0xA0 && b1 <= 0xBF)
                   : (c == 0xED) ? (b1 >= 0x80 && b1 <= 0x9F)
                                 : (b1 >= 0x80 && b1 <= 0xBF);
        if (b1ok && (b2 & 0xC0) == 0x80)
          len = 3;
      } else if (c >= 0xF0 && c <= 0xF4 && i + 3 < n) {
        unsigned char b1 = (unsigned char)s[i + 1];
        unsigned char b2 = (unsigned char)s[i + 2];
        unsigned char b3 = (unsigned char)s[i + 3];
        int b1ok = (c == 0xF0)   ? (b1 >= 0x90 && b1 <= 0xBF)
                   : (c == 0xF4) ? (b1 >= 0x80 && b1 <= 0x8F)
                                 : (b1 >= 0x80 && b1 <= 0xBF);
        if (b1ok && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80)
          len = 4;
      }
      if (len > 0) {
        fwrite(s + i, 1, len, f);
        i += len;
      } else {
        fputs("\\ufffd", f);
        i++;
      }
    }
  }
}

static inline void sz_json_fputs_escaped_szstr(FILE *f, const SzString *s) {
  if (s)
    sz_json_fputs_escaped_n(f, s->data, s->len);
}

static inline void sz_json_fputs_escaped(FILE *f, const char *s) {
  if (s)
    sz_json_fputs_escaped_n(f, s, strlen(s));
}

#endif
