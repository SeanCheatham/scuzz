#define _POSIX_C_SOURCE 200809L
#include "scuzz_rt.h"
#include "rt_util.h"
#include "net_transport.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>
#include <stdio.h>
#include <string.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <inttypes.h>

/* Built-in Net HTTP/1.0 client and serve. HTTPS uses OpenSSL.
 * DNS, connect, TLS, write, and read each wait at most 1000ms by default.
 * Prefer: wait=N sets a bounded response wait. A response
 * is (status, headers, body). HEAD finishes at the header. In-memory
 * bodies cap at 2 MiB. Serve binds 0.0.0.0 and/or ::. serveTls terminates TLS with a
 * process cert. serveTlsFiles reads the cert file and the key file.
 * A loopback https client skips verify. SCUZZ_NET_SESSION=1 verifies that
 * cert and reports certificate rejected. Failures use SzError code 6. */

typedef struct {
  int is_err;
  int retry; /* 1 = accept EAGAIN; caller must poll again */
  int drop;  /* 1 = close conn; persistent serve accepts the next client */
  union {
    SzError *err;
    void *ok;
  } as;
} NetResult;

/* DELAY wraps `r` in PURE (extra retain at run). Drop that retain here. */
static SzIo *unwrap_net(void *value, void *env) {
  (void)env;
  NetResult *r = (NetResult *)value;
  if (!r)
    return sz_io_fail_cstr("Net: null result");
  if (r->is_err) {
    SzError *err = r->as.err;
    r->as.err = NULL;
    sz_release(r);
    return fail_drop(err);
  }
  {
    void *ok = r->as.ok;
    r->as.ok = NULL;
    sz_release(r);
    return pure_drop(ok);
  }
}

static int http_resp_parts(void *resp, int64_t *status, SzMap **headers,
                           SzString **body) {
  SzPair *p = (SzPair *)resp;
  SzPair *inner;
  if (!p || !p->left || !p->right)
    return 0;
  inner = (SzPair *)p->right;
  if (status)
    *status = sz_unbox_i64(p->left);
  if (headers)
    *headers = (SzMap *)inner->left;
  if (body)
    *body = inner->right ? (SzString *)inner->right : NULL;
  return 1;
}

static int host_is_loopback(const char *host) {
  return sz_net_host_equal(host, "127.0.0.1") || sz_net_host_equal(host, "::1") ||
         sz_net_host_equal(host, "localhost");
}

typedef struct HttpSt {
  SzString *url;
  SzString *req_body;
  SzMap *req_headers;
  SzString *stream_path;
  SzMap *stream_headers;
  char method[16];
  int tls;
  int tls_up;
  int tls_want; /* 1 readable, 2 writable */
  SSL *ssl;
  int fd;
  int fd4;
  int fd6;
  int dns_fd;
  uint16_t dns_id_a;
  uint16_t dns_id_aaaa;
  int dns_hops;
  int got_a;
  int got_aaaa;
  int a_done;
  int aaaa_done;
  int he_wait4;
  int tcp_up;
  int dns_ns_ok;
  int64_t dns_deadline_ms;
  int64_t connect_deadline_ms;
  int64_t write_deadline_ms;
  int64_t read_deadline_ms;
  int64_t read_wait_ms;
  int64_t he_v4_at_ms;
  int http_port;
  int live_yields; /* refused connects yielded so a forked server can bind */
  struct sockaddr_in dns_ns;
  struct sockaddr_storage peer;
  struct sockaddr_storage peer4;
  struct sockaddr_storage peer6;
  socklen_t peer_len;
  socklen_t peer4_len;
  socklen_t peer6_len;
  char host[256];
  char dns_name[256];
  char path[SZ_NET_HTTP_TARGET_CAP];
  char *req;
  size_t req_len;
  size_t req_off;
  char *acc;
  size_t acc_cap;
  size_t total;
  int stream_fd;
  int stream_mode;
  int stream_opened;
  int stream_headers_done;
  int stream_has_length;
  int stream_chunked;
  int stream_chunk_state;
  int stream_chunk_crlf;
  int stream_line_cr;
  int stream_complete;
  int stream_status;
  uint64_t stream_expected;
  uint64_t stream_bytes;
  uint64_t stream_chunk_remaining;
  char stream_line[128];
  size_t stream_line_len;
} HttpSt;

static SzError *http_err(const HttpSt *st, const char *tail) {
  char buf[96];
  snprintf(buf, sizeof buf, "%s: %s", sz_net_http_op(st ? st->method : NULL), tail);
  return sz_error_new(6, buf);
}

static uint64_t g_dns_rng;
static int g_dns_rng_on;
static int g_test_ns_on;
static struct sockaddr_in g_test_ns;

uint64_t sz_os_entropy_u64(void); /* random.c */

static void dns_rng_seed(void) {
  /* The LCG increment is odd, so state 0 is valid. No zero guard. */
  if (g_dns_rng_on)
    return;
  g_dns_rng = sz_os_entropy_u64();
  g_dns_rng_on = 1;
}

static uint16_t dns_fresh_id(void) {
  uint16_t id;
  dns_rng_seed();
  do {
    g_dns_rng = g_dns_rng * 6364136223846793005ULL + 1;
    id = (uint16_t)(g_dns_rng >> 48);
  } while (id == 0);
  return id;
}

void sz_net_test_set_nameserver(const char *ipv4, int port) {
  memset(&g_test_ns, 0, sizeof g_test_ns);
  g_test_ns_on = 0;
  if (!ipv4)
    return;
  g_test_ns.sin_family = AF_INET;
  g_test_ns.sin_port = htons((uint16_t)(port > 0 ? port : 53));
  if (inet_pton(AF_INET, ipv4, &g_test_ns.sin_addr) != 1)
    return;
  g_test_ns_on = 1;
}

static int nameserver_addr(struct sockaddr_in *out) {
  FILE *f;
  char line[256];
  if (g_test_ns_on) {
    *out = g_test_ns;
    return 1;
  }
  f = fopen("/etc/resolv.conf", "r");
  if (!f)
    return 0;
  while (fgets(line, sizeof line, f)) {
    char ip[64];
    size_t i = 0;
    const char *p;
    if (strncmp(line, "nameserver", 10) != 0)
      continue;
    p = line + 10;
    while (*p == ' ' || *p == '\t')
      p++;
    while (*p && *p != ' ' && *p != '\t' && *p != '\n' && i + 1 < sizeof ip)
      ip[i++] = *p++;
    ip[i] = '\0';
    memset(out, 0, sizeof *out);
    out->sin_family = AF_INET;
    out->sin_port = htons(53);
    if (inet_pton(AF_INET, ip, &out->sin_addr) == 1) {
      fclose(f);
      return 1;
    }
  }
  fclose(f);
  return 0;
}

static uint16_t rd16(const uint8_t *p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void wr16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v >> 8);
  p[1] = (uint8_t)v;
}

static size_t dns_put_name(uint8_t *dst, size_t cap, const char *host) {
  size_t o = 0;
  const char *p = host;
  while (*p) {
    const char *dot = strchr(p, '.');
    size_t lab = dot ? (size_t)(dot - p) : strlen(p);
    if (lab == 0 || lab > 63 || o + 1 + lab + 1 > cap)
      return 0;
    dst[o++] = (uint8_t)lab;
    memcpy(dst + o, p, lab);
    o += lab;
    p = dot ? dot + 1 : p + lab;
  }
  if (o + 1 > cap)
    return 0;
  dst[o++] = 0;
  return o;
}

static size_t dns_build_query(uint8_t *buf, size_t cap, uint16_t id,
                              const char *host, uint16_t qtype) {
  size_t n;
  if (cap < 18)
    return 0;
  memset(buf, 0, 12);
  wr16(buf, id);
  wr16(buf + 2, 0x0100); /* RD */
  wr16(buf + 4, 1);
  n = dns_put_name(buf + 12, cap - 16, host);
  if (n == 0)
    return 0;
  wr16(buf + 12 + n, qtype);
  wr16(buf + 12 + n + 2, 1); /* IN */
  return 12 + n + 4;
}

static int dns_skip_name(const uint8_t *buf, size_t n, size_t *off) {
  size_t o = *off;
  size_t jumps = 0;
  int jumped = 0;
  size_t ret = 0;
  while (o < n) {
    uint8_t len = buf[o];
    if ((len & 0xC0) == 0xC0) {
      if (o + 1 >= n)
        return 0;
      if (!jumped) {
        ret = o + 2;
        jumped = 1;
      }
      o = (size_t)(((len & 0x3F) << 8) | buf[o + 1]);
      if (++jumps > 10)
        return 0;
      continue;
    }
    if (len == 0) {
      o++;
      *off = jumped ? ret : o;
      return 1;
    }
    if ((len & 0xC0) != 0)
      return 0;
    if (o + 1 + (size_t)len > n)
      return 0;
    o += 1 + (size_t)len;
  }
  return 0;
}

static int dns_read_name(const uint8_t *buf, size_t n, size_t *off, char *out,
                         size_t cap) {
  size_t o = *off;
  size_t jumps = 0;
  int jumped = 0;
  size_t ret = 0;
  size_t w = 0;
  if (!out || cap == 0)
    return 0;
  out[0] = '\0';
  while (o < n) {
    uint8_t len = buf[o];
    if ((len & 0xC0) == 0xC0) {
      if (o + 1 >= n)
        return 0;
      if (!jumped) {
        ret = o + 2;
        jumped = 1;
      }
      o = (size_t)(((len & 0x3F) << 8) | buf[o + 1]);
      if (++jumps > 10)
        return 0;
      continue;
    }
    if (len == 0) {
      o++;
      *off = jumped ? ret : o;
      if (w >= cap)
        return 0;
      out[w] = '\0';
      return 1;
    }
    if ((len & 0xC0) != 0)
      return 0;
    if (o + 1 + (size_t)len > n)
      return 0;
    if (w > 0) {
      if (w + 1 >= cap)
        return 0;
      out[w++] = '.';
    }
    if (w + (size_t)len >= cap)
      return 0;
    memcpy(out + w, buf + o + 1, (size_t)len);
    w += (size_t)len;
    o += 1 + (size_t)len;
  }
  return 0;
}

static int dns_name_eq(const char *a, const char *b) {
  size_t i;
  if (!a || !b)
    return 0;
  for (i = 0; a[i] || b[i]; i++) {
    unsigned char ca = (unsigned char)a[i];
    unsigned char cb = (unsigned char)b[i];
    if (ca >= 'A' && ca <= 'Z')
      ca = (unsigned char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z')
      cb = (unsigned char)(cb - 'A' + 'a');
    if (ca != cb)
      return 0;
  }
  return 1;
}

/* 1 = address, 2 = CNAME only, 3 = ignore packet, 4 = this type done, 0 = fail. */
static int dns_parse_answer(const uint8_t *buf, size_t n, uint16_t id,
                            const char *qname, struct in_addr *a_out,
                            uint8_t *aaaa, int *has_a, int *has_aaaa,
                            char *cname, size_t cname_cap) {
  uint16_t flags, qd, an, i, rcode;
  size_t o = 12;
  int got_a = 0;
  int got_aaaa = 0;
  if (has_a)
    *has_a = 0;
  if (has_aaaa)
    *has_aaaa = 0;
  if (cname && cname_cap)
    cname[0] = '\0';
  if (n < 12 || rd16(buf) != id)
    return 3;
  flags = rd16(buf + 2);
  if ((flags & 0x8000) == 0)
    return 3;
  if (flags & 0x0200)
    return 3; /* TC */
  rcode = (uint16_t)(flags & 0x000F);
  if (rcode == 3)
    return 4; /* NXDOMAIN: this type done; wait for the twin query */
  if (rcode != 0)
    return 4; /* SERVFAIL / FORMERR / REFUSED: this type done */
  qd = rd16(buf + 4);
  an = rd16(buf + 6);
  for (i = 0; i < qd; i++) {
    if (!dns_skip_name(buf, n, &o) || o + 4 > n)
      return 3;
    o += 4;
  }
  for (i = 0; i < an; i++) {
    uint16_t typ, cls, rdlen;
    char owner[256];
    if (!dns_read_name(buf, n, &o, owner, sizeof owner) || o + 10 > n)
      return 3;
    typ = rd16(buf + o);
    cls = rd16(buf + o + 2);
    rdlen = rd16(buf + o + 8);
    o += 10;
    if (o + rdlen > n)
      return 3;
    if (dns_name_eq(owner, qname) && cls == 1) {
      if (typ == 1 && rdlen == 4 && !got_a && a_out) {
        memcpy(&a_out->s_addr, buf + o, 4);
        got_a = 1;
      } else if (typ == 28 && rdlen == 16 && !got_aaaa && aaaa) {
        memcpy(aaaa, buf + o, 16);
        got_aaaa = 1;
      } else if (typ == 5 && cname && cname_cap && cname[0] == '\0') {
        char tmp[256];
          size_t c_off = o;
          if (dns_read_name(buf, n, &c_off, tmp, sizeof tmp) == 1 && tmp[0] &&
              strlen(tmp) < cname_cap)
            memcpy(cname, tmp, strlen(tmp) + 1);
      }
    }
    o += rdlen;
  }
  if (got_a && has_a)
    *has_a = 1;
  if (got_aaaa && has_aaaa)
    *has_aaaa = 1;
  if (got_a || got_aaaa)
    return 1;
  if (cname && cname[0])
    return 2;
  return 4;
}

static int dns_send_one(HttpSt *st, uint16_t qtype, uint16_t *id_out) {
  struct sockaddr_in ns;
  uint8_t q[512];
  size_t qn;
  ssize_t nsent;
  if (!st || !id_out || !nameserver_addr(&ns))
    return 0;
  st->dns_ns = ns;
  st->dns_ns_ok = 1;
  *id_out = dns_fresh_id();
  qn = dns_build_query(q, sizeof q, *id_out, st->dns_name, qtype);
  if (qn == 0)
    return 0;
  if (st->dns_fd < 0) {
    st->dns_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (st->dns_fd < 0)
      return 0;
    if (set_nonblock(st->dns_fd) != 0) {
      close(st->dns_fd);
      st->dns_fd = -1;
      return 0;
    }
  }
  nsent = sendto(st->dns_fd, q, qn, 0, (struct sockaddr *)&ns, sizeof ns);
  return nsent == (ssize_t)qn;
}

static int dns_send_pair(HttpSt *st) {
  if (!st)
    return 0;
  st->got_a = 0;
  st->got_aaaa = 0;
  st->a_done = 0;
  st->aaaa_done = 0;
  if (!dns_send_one(st, 1, &st->dns_id_a))
    return 0;
  return dns_send_one(st, 28, &st->dns_id_aaaa);
}

static void addr_set_v4(struct sockaddr_storage *ss, socklen_t *len,
                       struct in_addr a, int port) {
  struct sockaddr_in *a4;
  if (!ss || !len)
    return;
  memset(ss, 0, sizeof(*ss));
  a4 = (struct sockaddr_in *)ss;
  a4->sin_family = AF_INET;
  a4->sin_port = htons((uint16_t)port);
  a4->sin_addr = a;
  *len = sizeof(*a4);
}

static void addr_set_v6(struct sockaddr_storage *ss, socklen_t *len,
                       const uint8_t *addr16, int port) {
  struct sockaddr_in6 *a6;
  if (!ss || !len || !addr16)
    return;
  memset(ss, 0, sizeof(*ss));
  a6 = (struct sockaddr_in6 *)ss;
  a6->sin6_family = AF_INET6;
#ifdef __APPLE__
  a6->sin6_len = (uint8_t)sizeof(*a6);
#endif
  a6->sin6_port = htons((uint16_t)port);
  memcpy(&a6->sin6_addr, addr16, 16);
  *len = sizeof(*a6);
}

#define HE_A_DELAY_MS 250
#define HE_CONNECT_MS 1000
#define HE_DNS_MS 1000
#define HE_READ_MS 1000
#define HE_REQ_MS 1000
#define HE_WRITE_MS 1000
#define HE_BODY_MAX SZ_HTTP_BODY_MAX
#define HE_HEADER_MAX (16u * 1024u)
#define HE_RESP_MAX (HE_BODY_MAX + HE_HEADER_MAX)

/* Close sockets and drop URL/buffers. A second call is a no-op. Cancel and
 * success both run this through IO.ensure. */
static void http_free(HttpSt *st) {
  if (!st)
    return;
  if (st->fd4 >= 0 && st->fd4 != st->fd)
    close(st->fd4);
  if (st->fd6 >= 0 && st->fd6 != st->fd)
    close(st->fd6);
  st->fd4 = -1;
  st->fd6 = -1;
  if (st->fd >= 0) {
    close(st->fd);
    st->fd = -1;
  }
  if (st->dns_fd >= 0) {
    close(st->dns_fd);
    st->dns_fd = -1;
  }
  if (st->stream_fd >= 0) {
    close(st->stream_fd);
    st->stream_fd = -1;
  }
  if (st->stream_mode && st->stream_opened && !st->stream_complete && st->stream_path)
    unlink(sz_string_cstr(st->stream_path));
  if (st->ssl) {
    SSL_free(st->ssl);
    st->ssl = NULL;
  }
  sz_release(st->req_body);
  st->req_body = NULL;
  sz_release(st->req_headers);
  st->req_headers = NULL;
  sz_free(st->req);
  st->req = NULL;
  sz_free(st->acc);
  st->acc = NULL;
  st->acc_cap = 0;
  sz_release(st->url);
  st->url = NULL;
  sz_release(st->stream_path);
  st->stream_path = NULL;
  sz_release(st->stream_headers);
  st->stream_headers = NULL;
}

static void *http_cleanup(void *env) {
  http_free((HttpSt *)env);
  return NULL;
}

static void *http_start(void *env) {
  HttpSt *st = (HttpSt *)env;
  NetResult *r = (NetResult *)rc_box_zero(sizeof(NetResult));
  const char *url = sz_string_cstr(st->url);
  int port = 80;
  int is_v6 = 0;
  int tls = 0;
  struct sockaddr_in *a4;
  struct sockaddr_in6 *a6;

  int url_ok;

  url_ok = sz_net_parse_http_url(url, st->host, sizeof st->host, st->path, sizeof st->path,
                          &port, &is_v6, &tls);
  if (url_ok < 0) {
    r->is_err = 1;
    r->as.err = http_err(st, "invalid port");
    return r;
  }
  if (url_ok != 1) {
    r->is_err = 1;
    r->as.err = http_err(st, "invalid URL");
    return r;
  }
  if (st->stream_mode) {
    if (!st->stream_path || !sz_string_len(st->stream_path) ||
        strlen(sz_string_cstr(st->stream_path)) != (size_t)sz_string_len(st->stream_path)) {
      r->is_err = 1;
      r->as.err = http_err(st, "invalid output path");
      return r;
    }
    st->stream_fd = open(sz_string_cstr(st->stream_path),
                         O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (st->stream_fd < 0) {
      r->is_err = 1;
      r->as.err = http_err(st, "cannot create output file");
      return r;
    }
    st->stream_opened = 1;
  }
  if (sz_net_live_replay()) {
    if (!sz_net_host_is_loopback(st->host)) {
      r->is_err = 1;
      r->as.err = http_err(st, "live replay rejects non-loopback");
      return r;
    }
    if (sz_net_host_equal(st->host, "localhost")) {
      memcpy(st->host, "127.0.0.1", 10);
      is_v6 = 0;
    }
  }
  st->http_port = port;
  st->tls = tls;
  memset(&st->peer, 0, sizeof st->peer);
  if (is_v6) {
    a6 = (struct sockaddr_in6 *)&st->peer;
    a6->sin6_family = AF_INET6;
#ifdef __APPLE__
    a6->sin6_len = (uint8_t)sizeof(*a6);
#endif
    a6->sin6_port = htons((uint16_t)port);
    st->peer_len = sizeof(*a6);
    if (inet_pton(AF_INET6, st->host, &a6->sin6_addr) != 1) {
      r->is_err = 1;
      r->as.err = http_err(st, "invalid IPv6 literal");
      return r;
    }
    r->is_err = 0;
    return r;
  }
  a4 = (struct sockaddr_in *)&st->peer;
  a4->sin_family = AF_INET;
  a4->sin_port = htons((uint16_t)port);
  st->peer_len = sizeof(*a4);
  if (inet_pton(AF_INET, st->host, &a4->sin_addr) == 1) {
    r->is_err = 0;
    return r;
  }
  if (strlen(st->host) >= sizeof st->dns_name) {
    r->is_err = 1;
    r->as.err = http_err(st, "DNS failed");
    return r;
  }
  memcpy(st->dns_name, st->host, strlen(st->host) + 1);
  if (!dns_send_pair(st)) {
    r->is_err = 1;
    r->as.err = http_err(st, "DNS failed");
    return r;
  }
  st->dns_deadline_ms = sz_clock_monotonic_ms_sync() + HE_DNS_MS;
  r->is_err = 0;
  return r;
}

static void *dns_wait_more(HttpSt *st, NetResult *r) {
  if (st->a_done && st->aaaa_done) {
    if (!st->got_a && !st->got_aaaa) {
      r->is_err = 1;
      r->as.err = http_err(st, "DNS failed");
      return r;
    }
    close(st->dns_fd);
    st->dns_fd = -1;
    r->is_err = 0;
    return r;
  }
  if (sz_clock_monotonic_ms_sync() >= st->dns_deadline_ms) {
    if (st->got_a || st->got_aaaa) {
      close(st->dns_fd);
      st->dns_fd = -1;
      r->is_err = 0;
      return r;
    }
    r->is_err = 1;
    r->as.err = http_err(st, "DNS timed out");
    return r;
  }
  r->retry = 1;
  return r;
}

static void *http_dns_recv(void *env) {
  HttpSt *st = (HttpSt *)env;
  NetResult *r = (NetResult *)rc_box_zero(sizeof(NetResult));
  uint8_t buf[512];
  ssize_t n;
  struct sockaddr_in from;
  socklen_t flen = sizeof from;

  memset(&from, 0, sizeof from);
  n = recvfrom(st->dns_fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &flen);
  if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
    return dns_wait_more(st, r);
  if (n < 0) {
    r->is_err = 1;
    r->as.err = http_err(st, "DNS failed");
    return r;
  }
  if (st->dns_ns_ok &&
      (from.sin_family != AF_INET || from.sin_port != st->dns_ns.sin_port ||
       from.sin_addr.s_addr != st->dns_ns.sin_addr.s_addr))
    return dns_wait_more(st, r);
  if (n < 12) {
    r->is_err = 1;
    r->as.err = http_err(st, "DNS failed");
    return r;
  }
  {
    uint16_t id = rd16(buf);
    char cname[256];
    uint8_t aaaa[16];
    struct in_addr a4;
    int has_a = 0;
    int has_aaaa = 0;
    int kind;
    if (id != st->dns_id_a && id != st->dns_id_aaaa)
      return dns_wait_more(st, r);
    kind = dns_parse_answer(buf, (size_t)n, id, st->dns_name, &a4, aaaa, &has_a,
                            &has_aaaa, cname, sizeof cname);
    if (kind == 3)
      return dns_wait_more(st, r);
    if (kind == 1) {
      if (has_a) {
        addr_set_v4(&st->peer4, &st->peer4_len, a4, st->http_port);
        st->got_a = 1;
        st->a_done = 1;
      }
      if (has_aaaa) {
        addr_set_v6(&st->peer6, &st->peer6_len, aaaa, st->http_port);
        st->got_aaaa = 1;
        st->aaaa_done = 1;
      }
    } else if (kind == 2 && st->dns_hops < 5 && strlen(cname) > 0 &&
               strlen(cname) < sizeof st->dns_name) {
      st->dns_hops++;
      memcpy(st->dns_name, cname, strlen(cname) + 1);
      if (!dns_send_pair(st)) {
        r->is_err = 1;
        r->as.err = http_err(st, "DNS failed");
        return r;
      }
    } else if (kind == 4) {
      if (id == st->dns_id_a)
        st->a_done = 1;
      if (id == st->dns_id_aaaa)
        st->aaaa_done = 1;
    } else {
      r->is_err = 1;
      r->as.err = http_err(st, "DNS failed");
      return r;
    }
    return dns_wait_more(st, r);
  }
}

static void *http_check_write(void *env);

/* RFC 9110: omit the port when it is the default for the scheme. */
static void http_fmt_hosthdr(char *dst, size_t cap, const char *host, int port,
                            int def_port) {
  int v6 = host && strchr(host, ':') != NULL;
  if (!dst || cap == 0)
    return;
  if (!host)
    host = "";
  if (def_port <= 0)
    def_port = 80;
  if (port != def_port) {
    if (v6)
      snprintf(dst, cap, "[%s]:%d", host, port);
    else
      snprintf(dst, cap, "%s:%d", host, port);
    return;
  }
  if (v6)
    snprintf(dst, cap, "[%s]", host);
  else
    snprintf(dst, cap, "%s", host);
}

void sz_net_test_http_host_header(const char *host, int port, char *out,
                                 size_t cap) {
  http_fmt_hosthdr(out, cap, host, port, 80);
}

static int http_build_req(HttpSt *st) {
  char hosthdr[300];
  const char *method = st->method[0] ? st->method : "GET";
  const char *body = st->req_body ? sz_string_cstr(st->req_body) : "";
  size_t blen = st->req_body ? (size_t)sz_string_len(st->req_body) : 0;
  int has_body = strcmp(method, "POST") == 0 || strcmp(method, "PUT") == 0 ||
                 strcmp(method, "PATCH") == 0;
  char hdr[SZ_NET_HTTP_TARGET_CAP + 512];
  int hn;
  size_t nreq;
  size_t extra = 0;
  size_t off;
  SzList *rows = sz_map_to_list(st->req_headers);
  SzList *it;
  for (it = rows; it && !sz_list_is_empty(it); it = sz_list_tail(it)) {
    SzPair *kv = (SzPair *)sz_list_head(it);
    extra += (size_t)sz_string_len(kv->left) + (size_t)sz_string_len(kv->right) + 4;
  }
  http_fmt_hosthdr(hosthdr, sizeof hosthdr, st->host, st->http_port,
                   st->tls ? 443 : 80);
  if (has_body)
    hn = snprintf(hdr, sizeof hdr,
                  "%s %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n"
                  "Content-Length: %zu\r\n",
                  method, st->path, hosthdr, blen);
  else
    hn = snprintf(hdr, sizeof hdr,
                  "%s %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n",
                  method, st->path, hosthdr);
  if (hn < 0 || (size_t)hn >= sizeof hdr) {
    sz_release(rows);
    return 0;
  }
  nreq = (size_t)hn + extra + 2 + (has_body ? blen : 0);
  st->req = (char *)sz_alloc(nreq + 1);
  memcpy(st->req, hdr, (size_t)hn);
  off = (size_t)hn;
  for (it = rows; it && !sz_list_is_empty(it); it = sz_list_tail(it)) {
    SzPair *kv = (SzPair *)sz_list_head(it);
    off += (size_t)snprintf(st->req + off, nreq + 1 - off, "%s: %s\r\n",
                           sz_string_cstr(kv->left), sz_string_cstr(kv->right));
  }
  sz_release(rows);
  memcpy(st->req + off, "\r\n", 2);
  off += 2;
  if (has_body && blen)
    memcpy(st->req + off, body, blen);
  st->req[nreq] = '\0';
  st->req_len = nreq;
  st->req_off = 0;
  st->acc = (char *)sz_alloc(1);
  st->acc[0] = '\0';
  st->acc_cap = 1;
  st->total = 0;
  return 1;
}

static SSL_CTX *g_http_ssl_ctx;

static SSL_CTX *http_ssl_ctx(void) {
  if (g_http_ssl_ctx)
    return g_http_ssl_ctx;
  g_http_ssl_ctx = SSL_CTX_new(TLS_client_method());
  if (!g_http_ssl_ctx)
    return NULL;
  SSL_CTX_set_verify(g_http_ssl_ctx, SSL_VERIFY_PEER, NULL);
  SSL_CTX_set_default_verify_paths(g_http_ssl_ctx);
  SSL_CTX_set_min_proto_version(g_http_ssl_ctx, TLS1_2_VERSION);
  return g_http_ssl_ctx;
}

static int http_tls_want(SSL *ssl, int n) {
  int e = SSL_get_error(ssl, n);
  if (e == SSL_ERROR_WANT_READ)
    return 1;
  if (e == SSL_ERROR_WANT_WRITE)
    return 2;
  return 0;
}

/* URLSession verifies loopback certificates. The OpenSSL client does not. */
static int http_session_client(void) {
  const char *session = getenv("SCUZZ_NET_SESSION");
  return session && session[0] == '1';
}

static const char *http_tls_fail(const HttpSt *st) {
  if (http_session_client() && st && st->ssl &&
      SSL_get_verify_result(st->ssl) != X509_V_OK)
    return "certificate rejected";
  return "TLS failed";
}

static void *http_tls_step(HttpSt *st, NetResult *r) {
  int n;
  int want;
  SSL_CTX *ctx;
  if (!st->ssl) {
    ctx = http_ssl_ctx();
    if (!ctx) {
      r->is_err = 1;
      r->as.err = http_err(st, "TLS failed");
      return r;
    }
    st->ssl = SSL_new(ctx);
    if (!st->ssl || SSL_set_fd(st->ssl, st->fd) != 1) {
      r->is_err = 1;
      r->as.err = http_err(st, "TLS failed");
      return r;
    }
    SSL_set_connect_state(st->ssl);
    SSL_set_tlsext_host_name(st->ssl, st->host);
    if (host_is_loopback(st->host) && !http_session_client())
      SSL_set_verify(st->ssl, SSL_VERIFY_NONE, NULL);
    else
      SSL_set1_host(st->ssl, st->host);
    SSL_set_mode(st->ssl, SSL_MODE_ENABLE_PARTIAL_WRITE |
                              SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  }
  n = SSL_connect(st->ssl);
  if (n == 1) {
    st->tls_up = 1;
    st->tls_want = 0;
    r->is_err = 0;
    r->retry = 1;
    return r;
  }
  want = http_tls_want(st->ssl, n);
  if (want) {
    if (sz_clock_monotonic_ms_sync() >= st->write_deadline_ms) {
      r->is_err = 1;
      r->as.err = http_err(st, "TLS timed out");
      return r;
    }
    st->tls_want = want;
    r->retry = 1;
    return r;
  }
  r->is_err = 1;
  r->as.err = http_err(st, http_tls_fail(st));
  return r;
}

static void *http_tcp_connect(void *env) {
  HttpSt *st = (HttpSt *)env;
  NetResult *r = (NetResult *)rc_box_zero(sizeof(NetResult));
  int fd;

  if (st->got_aaaa)
    st->fd6 = tcp_begin((struct sockaddr *)&st->peer6, st->peer6_len);
  if (st->got_a && st->fd6 < 0)
    st->fd4 = tcp_begin((struct sockaddr *)&st->peer4, st->peer4_len);
  st->he_wait4 = st->got_a && st->fd6 >= 0;
  if (st->got_a || st->got_aaaa) {
    if (st->fd4 < 0 && st->fd6 < 0) {
      r->is_err = 1;
      r->as.err = http_err(st, "connect failed");
      return r;
    }
    if (st->he_wait4 || (st->fd4 >= 0 && st->fd6 >= 0))
      st->fd = -1;
    else {
      st->fd = st->fd4 >= 0 ? st->fd4 : st->fd6;
      st->fd4 = -1;
      st->fd6 = -1;
    }
    if (!http_build_req(st)) {
      r->is_err = 1;
      r->as.err = http_err(st, "request failed");
      return r;
    }
    st->connect_deadline_ms = sz_clock_monotonic_ms_sync() + HE_CONNECT_MS;
    if (st->he_wait4)
      st->he_v4_at_ms = sz_clock_monotonic_ms_sync() + HE_A_DELAY_MS;
    r->is_err = 0;
    return r;
  }
  fd = tcp_begin((struct sockaddr *)&st->peer, st->peer_len);
  if (fd < 0) {
    if (sz_net_live_replay() &&
        (errno == ECONNREFUSED || errno == ECONNRESET) && st->live_yields < 64) {
      st->live_yields++;
      r->retry = 1;
      return r;
    }
    r->is_err = 1;
    r->as.err = http_err(st, "connect failed");
    return r;
  }
  st->fd = fd;
  if (!http_build_req(st)) {
    r->is_err = 1;
    r->as.err = http_err(st, "request failed");
    return r;
  }
  st->connect_deadline_ms = sz_clock_monotonic_ms_sync() + HE_CONNECT_MS;
  r->is_err = 0;
  return r;
}

static int fd_pollout(int fd) {
  struct pollfd p;
  if (fd < 0)
    return 0;
  memset(&p, 0, sizeof p);
  p.fd = fd;
  p.events = POLLOUT;
  return poll(&p, 1, 0) > 0 && (p.revents & (POLLOUT | POLLERR | POLLHUP));
}

static int fd_soerr(int fd) {
  int so = 0;
  socklen_t sl = sizeof so;
  if (fd < 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &so, &sl) != 0)
    return -1;
  return so;
}

static void he_take(HttpSt *st, int win, int lose) {
  if (lose >= 0)
    close(lose);
  st->fd = win;
  st->fd4 = -1;
  st->fd6 = -1;
  st->he_wait4 = 0;
}

static int he_start_v4(HttpSt *st) {
  st->he_wait4 = 0;
  if (!st->got_a || st->fd4 >= 0)
    return 1;
  st->fd4 = tcp_begin((struct sockaddr *)&st->peer4, st->peer4_len);
  return st->fd4 >= 0;
}

static void *http_he_pick(HttpSt *st) {
  NetResult *r = (NetResult *)rc_box_zero(sizeof(NetResult));
  int w6 = fd_pollout(st->fd6);
  int w4 = fd_pollout(st->fd4);
  int e6 = fd_soerr(st->fd6);
  int e4 = fd_soerr(st->fd4);
  if (w6 && e6 == 0) {
    he_take(st, st->fd6, st->fd4);
    sz_release(r);
    return http_check_write(st);
  }
  if (w4 && e4 == 0) {
    he_take(st, st->fd4, st->fd6);
    sz_release(r);
    return http_check_write(st);
  }
  if (w6 && e6 != 0) {
    close(st->fd6);
    st->fd6 = -1;
  }
  if (w4 && e4 != 0) {
    close(st->fd4);
    st->fd4 = -1;
  }
  if (st->he_wait4 && st->fd4 < 0)
    he_start_v4(st);
  if (st->fd4 < 0 && st->fd6 < 0) {
    r->is_err = 1;
    r->as.err = http_err(st, "connect failed");
    return r;
  }
  if (sz_clock_monotonic_ms_sync() >= st->connect_deadline_ms) {
    r->is_err = 1;
    r->as.err = http_err(st, "connect timed out");
    return r;
  }
  r->retry = 1;
  return r;
}

static void *http_check_write(void *env) {
  HttpSt *st = (HttpSt *)env;
  NetResult *r;
  int so = 0;
  socklen_t sl = sizeof so;
  ssize_t n;
  int need_out;

  if (st->fd < 0)
    return http_he_pick(st);
  r = (NetResult *)rc_box_zero(sizeof(NetResult));
  need_out = !(st->tcp_up && st->tls && !st->tls_up && st->tls_want == 1);
  if (need_out && !fd_pollout(st->fd)) {
    int64_t dl = st->tcp_up ? st->write_deadline_ms : st->connect_deadline_ms;
    if (sz_clock_monotonic_ms_sync() >= dl) {
      r->is_err = 1;
      r->as.err = http_err(st, st->tcp_up ? "write timed out" : "connect timed out");
      return r;
    }
    r->retry = 1;
    return r;
  }

  if (!st->tcp_up) {
    if (getsockopt(st->fd, SOL_SOCKET, SO_ERROR, &so, &sl) != 0 || so != 0) {
      if (sz_net_live_replay() &&
          (so == ECONNREFUSED || so == ECONNRESET) && st->live_yields < 64) {
        close(st->fd);
        st->fd = -1;
        st->live_yields++;
        r->retry = 1;
        return r;
      }
      r->is_err = 1;
      r->as.err = http_err(st, "connect failed");
      return r;
    }
    st->tcp_up = 1;
    st->write_deadline_ms = sz_clock_monotonic_ms_sync() + HE_WRITE_MS;
  }
  if (st->tls && !st->tls_up)
    return http_tls_step(st, r);
  if (st->ssl) {
    n = SSL_write(st->ssl, st->req + st->req_off, (int)(st->req_len - st->req_off));
    if (n <= 0) {
      int want = http_tls_want(st->ssl, n);
      if (want) {
        if (sz_clock_monotonic_ms_sync() >= st->write_deadline_ms) {
          r->is_err = 1;
          r->as.err = http_err(st, "write timed out");
          return r;
        }
        st->tls_want = want;
        r->retry = 1;
        return r;
      }
      r->is_err = 1;
      r->as.err = http_err(st, "write failed");
      return r;
    }
  } else {
#ifdef MSG_NOSIGNAL
    n = send(st->fd, st->req + st->req_off, st->req_len - st->req_off, MSG_NOSIGNAL);
#else
    n = write(st->fd, st->req + st->req_off, st->req_len - st->req_off);
#endif
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (sz_clock_monotonic_ms_sync() >= st->write_deadline_ms) {
        r->is_err = 1;
        r->as.err = http_err(st, "write timed out");
        return r;
      }
      r->retry = 1;
      return r;
    }
    if (n <= 0) {
      r->is_err = 1;
      r->as.err = http_err(st, "write failed");
      return r;
    }
  }
  st->req_off += (size_t)n;
  if (st->req_off < st->req_len) {
    if (sz_clock_monotonic_ms_sync() >= st->write_deadline_ms) {
      r->is_err = 1;
      r->as.err = http_err(st, "write timed out");
      return r;
    }
    r->retry = 1;
  }
  st->tls_want = 0;
  return r;
}

static int ascii_ieq(const char *a, const char *b, size_t n) {
  size_t i;
  for (i = 0; i < n; i++) {
    unsigned char ca = (unsigned char)a[i];
    unsigned char cb = (unsigned char)b[i];
    if (ca >= 'A' && ca <= 'Z')
      ca = (unsigned char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z')
      cb = (unsigned char)(cb - 'A' + 'a');
    if (ca != cb)
      return 0;
  }
  return 1;
}

static size_t http_hdr_len(const char *acc, size_t total) {
  size_t i;
  if (!acc || total < 4)
    return 0;
  for (i = 0; i + 3 < total; i++) {
    if (acc[i] == '\r' && acc[i + 1] == '\n' && acc[i + 2] == '\r' &&
        acc[i + 3] == '\n')
      return i + 4;
  }
  return 0;
}

static int http_status_code(const char *acc, size_t hdr_len) {
  size_t line = 0;
  size_t i;
  if (!acc || hdr_len < 12)
    return -1;
  while (line + 1 < hdr_len && !(acc[line] == '\r' && acc[line + 1] == '\n'))
    line++;
  if (memcmp(acc, "HTTP/1.", 7) != 0)
    return -1;
  i = 8;
  while (i < line && acc[i] != ' ')
    i++;
  while (i < line && acc[i] == ' ')
    i++;
  if (i + 3 > line)
    return -1;
  if (acc[i] < '0' || acc[i] > '9' || acc[i + 1] < '0' || acc[i + 1] > '9' ||
      acc[i + 2] < '0' || acc[i + 2] > '9')
    return -1;
  return (acc[i] - '0') * 100 + (acc[i + 1] - '0') * 10 + (acc[i + 2] - '0');
}

/* Field name match. Strip OWS around the name so `Transfer-Encoding :` still
 * matches. */
static int http_field_name_eq(const char *acc, size_t start, size_t colon,
                              const char *name) {
  size_t nlen;
  size_t a;
  size_t b;
  if (!acc || !name || colon < start)
    return 0;
  nlen = strlen(name);
  a = start;
  b = colon;
  while (a < b && (acc[a] == ' ' || acc[a] == '\t'))
    a++;
  while (b > a && (acc[b - 1] == ' ' || acc[b - 1] == '\t'))
    b--;
  if ((size_t)(b - a) != nlen)
    return 0;
  return ascii_ieq(acc + a, name, nlen);
}

static int http_header_present(const char *acc, size_t hdr_len, const char *name) {
  size_t i = 0;
  while (i + 1 < hdr_len && !(acc[i] == '\r' && acc[i + 1] == '\n'))
    i++;
  i += 2;
  while (i < hdr_len) {
    size_t start = i;
    size_t colon;
    if (acc[i] == '\r')
      break;
    while (i + 1 < hdr_len && !(acc[i] == '\r' && acc[i + 1] == '\n'))
      i++;
    colon = start;
    while (colon < i && acc[colon] != ':')
      colon++;
    if (colon < i && http_field_name_eq(acc, start, colon, name))
      return 1;
    i += 2;
  }
  return 0;
}

static int http_content_length(const char *acc, size_t hdr_len, size_t *out) {
  size_t i = 0;
  const char *name = "Content-Length";
  int found = 0;
  while (i + 1 < hdr_len && !(acc[i] == '\r' && acc[i + 1] == '\n'))
    i++;
  i += 2;
  while (i < hdr_len) {
    size_t start = i;
    size_t colon;
    if (acc[i] == '\r')
      break;
    while (i + 1 < hdr_len && !(acc[i] == '\r' && acc[i + 1] == '\n'))
      i++;
    colon = start;
    while (colon < i && acc[colon] != ':')
      colon++;
    if (colon < i && http_field_name_eq(acc, start, colon, name)) {
      unsigned long v = 0;
      size_t p = colon + 1;
      int digits = 0;
      if (found)
        return 0;
      while (p < i && (acc[p] == ' ' || acc[p] == '\t'))
        p++;
      if (p >= i || acc[p] < '0' || acc[p] > '9')
        return 0;
      while (p < i && acc[p] >= '0' && acc[p] <= '9') {
        v = v * 10UL + (unsigned long)(acc[p] - '0');
        p++;
        digits++;
        if (digits > 10 || v > (unsigned long)HE_BODY_MAX)
          return 0;
      }
      while (p < i && (acc[p] == ' ' || acc[p] == '\t'))
        p++;
      if (p != i)
        return 0;
      *out = (size_t)v;
      found = 1;
    }
    i += 2;
  }
  return found;
}

static const char *http_reason(int status) {
  switch (status) {
  case 200:
    return "OK";
  case 201:
    return "Created";
  case 204:
    return "No Content";
  case 301:
    return "Moved Permanently";
  case 302:
    return "Found";
  case 304:
    return "Not Modified";
  case 400:
    return "Bad Request";
  case 401:
    return "Unauthorized";
  case 403:
    return "Forbidden";
  case 404:
    return "Not Found";
  case 405:
    return "Method Not Allowed";
  case 500:
    return "Internal Server Error";
  case 502:
    return "Bad Gateway";
  case 503:
    return "Service Unavailable";
  default:
    return "Response";
  }
}

static SzMap *http_parse_headers(const char *acc, size_t hdr_len) {
  SzMap *m = NULL;
  size_t i = 0;
  if (!acc || hdr_len < 4)
    return NULL;
  while (i + 1 < hdr_len && !(acc[i] == '\r' && acc[i + 1] == '\n'))
    i++;
  i += 2;
  while (i < hdr_len) {
    size_t start = i;
    size_t colon;
    size_t end;
    if (acc[i] == '\r')
      break;
    while (i + 1 < hdr_len && !(acc[i] == '\r' && acc[i + 1] == '\n'))
      i++;
    end = i;
    colon = start;
    while (colon < end && acc[colon] != ':')
      colon++;
    if (colon < end) {
      size_t ns = start;
      size_t ne = colon;
      size_t vs = colon + 1;
      size_t ve = end;
      while (ns < ne && (acc[ns] == ' ' || acc[ns] == '\t'))
        ns++;
      while (ne > ns && (acc[ne - 1] == ' ' || acc[ne - 1] == '\t'))
        ne--;
      while (vs < ve && (acc[vs] == ' ' || acc[vs] == '\t'))
        vs++;
      while (ve > vs && (acc[ve - 1] == ' ' || acc[ve - 1] == '\t'))
        ve--;
      if (ne > ns) {
        SzString *name = sz_string_from_bytes(acc + ns, ne - ns);
        SzString *val = sz_string_from_bytes(acc + vs, ve - vs);
        if (sz_net_host_equal(sz_string_cstr(name), "link")) {
          SzString *old;
          sz_release(name);
          name = sz_string_from_cstr("Link");
          old = sz_map_get_or(m, name, NULL);
          if (old) {
            SzString *comma = sz_string_from_cstr(",");
            SzString *prefix = sz_string_concat(old, comma);
            SzString *combined = sz_string_concat(prefix, val);
            sz_release(comma);
            sz_release(prefix);
            sz_release(val);
            val = combined;
          }
        }
        SzMap *n = sz_map_set(m, name, val, 1);
        sz_release(m);
        sz_release(name);
        sz_release(val);
        m = n;
      }
    }
    i += 2;
  }
  return m;
}

static void http_finish_resp(HttpSt *st, NetResult *r, int status, size_t hdr,
                             const char *body, size_t blen) {
  SzMap *headers = http_parse_headers(st->acc, hdr);
  SzString *payload = sz_string_from_bytes(body ? body : "", blen);
  r->is_err = 0;
  r->as.ok = sz_net_http_resp(status, headers, payload);
  sz_release(headers);
  sz_release(payload);
}

static int http_content_length_stream(const char *acc, size_t hdr_len,
                                      uint64_t *out) {
  size_t i = 0;
  int found = 0;
  while (i + 1 < hdr_len && !(acc[i] == '\r' && acc[i + 1] == '\n')) i++;
  i += 2;
  while (i < hdr_len) {
    size_t start = i, colon;
    if (acc[i] == '\r') break;
    while (i + 1 < hdr_len && !(acc[i] == '\r' && acc[i + 1] == '\n')) i++;
    colon = start;
    while (colon < i && acc[colon] != ':') colon++;
    if (colon < i && http_field_name_eq(acc, start, colon, "Content-Length")) {
      size_t p = colon + 1;
      uint64_t value = 0;
      if (found) return 0;
      while (p < i && (acc[p] == ' ' || acc[p] == '\t')) p++;
      if (p >= i || acc[p] < '0' || acc[p] > '9') return 0;
      while (p < i && acc[p] >= '0' && acc[p] <= '9') {
        unsigned digit = (unsigned)(acc[p++] - '0');
        if (value > (UINT64_MAX - digit) / 10) return 0;
        value = value * 10 + digit;
      }
      while (p < i && (acc[p] == ' ' || acc[p] == '\t')) p++;
      if (p != i) return 0;
      *out = value;
      found = 1;
    }
    i += 2;
  }
  return found;
}

static int http_header_value_is(const char *acc, size_t hdr_len,
                                const char *name, const char *wanted) {
  size_t i = 0;
  while (i + 1 < hdr_len && !(acc[i] == '\r' && acc[i + 1] == '\n')) i++;
  i += 2;
  while (i < hdr_len) {
    size_t start = i, colon, end, value;
    if (acc[i] == '\r') break;
    while (i + 1 < hdr_len && !(acc[i] == '\r' && acc[i + 1] == '\n')) i++;
    end = i;
    colon = start;
    while (colon < end && acc[colon] != ':') colon++;
    if (colon < end && http_field_name_eq(acc, start, colon, name)) {
      value = colon + 1;
      while (value < end && (acc[value] == ' ' || acc[value] == '\t')) value++;
      while (end > value && (acc[end - 1] == ' ' || acc[end - 1] == '\t')) end--;
      return ascii_ieq(acc + value, wanted, end - value);
    }
    i += 2;
  }
  return 0;
}

static int http_stream_write(HttpSt *st, const char *data, size_t len) {
  size_t off = 0;
  if (st->stream_bytes > (uint64_t)INT64_MAX ||
      (uint64_t)len > (uint64_t)INT64_MAX - st->stream_bytes)
    return 0;
  while (off < len) {
    ssize_t n = write(st->stream_fd, data + off, len - off);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return 0;
    off += (size_t)n;
  }
  st->stream_bytes += len;
  return 1;
}

static void http_finish_file_resp(HttpSt *st, NetResult *r) {
  void *status = sz_box_i64(st->stream_status);
  void *bytes = sz_box_i64((int64_t)st->stream_bytes);
  SzPair *inner = sz_pair_new(st->stream_headers, bytes);
  SzPair *outer = sz_pair_new(status, inner);
  if (fsync(st->stream_fd) != 0) {
    sz_release(status);
    sz_release(bytes);
    sz_release(inner);
    sz_release(outer);
    r->is_err = 1;
    r->as.err = http_err(st, "cannot sync output file");
    return;
  }
  st->stream_complete = 1;
  r->is_err = 0;
  r->as.ok = outer;
  sz_release(status);
  sz_release(bytes);
  sz_release(inner);
}

static int http_stream_chunks(HttpSt *st, const char *data, size_t len, int eof,
                              NetResult *r) {
  size_t i = 0;
  while (i < len) {
    if (st->stream_chunk_state == 0 || st->stream_chunk_state == 3) {
      char c = data[i++];
      if (st->stream_line_cr) {
        st->stream_line_cr = 0;
        if (c != '\n') {
          r->is_err = 1;
          r->as.err = http_err(st, "invalid chunk framing");
          return 1;
        }
        if (st->stream_chunk_state == 0) {
          size_t p = 0;
          uint64_t chunk = 0;
          int digits = 0;
          while (p < st->stream_line_len && st->stream_line[p] != ';') {
            int digit;
            char h = st->stream_line[p++];
            if (h >= '0' && h <= '9') digit = h - '0';
            else if (h >= 'a' && h <= 'f') digit = h - 'a' + 10;
            else if (h >= 'A' && h <= 'F') digit = h - 'A' + 10;
            else {
              r->is_err = 1;
              r->as.err = http_err(st, "invalid chunk size");
              return 1;
            }
            if (chunk > (UINT64_MAX - (unsigned)digit) / 16) {
              r->is_err = 1;
              r->as.err = http_err(st, "invalid chunk size");
              return 1;
            }
            chunk = chunk * 16 + (unsigned)digit;
            digits++;
          }
          if (!digits || chunk > (uint64_t)INT64_MAX - st->stream_bytes) {
            r->is_err = 1;
            r->as.err = http_err(st, "invalid chunk size");
            return 1;
          }
          st->stream_chunk_remaining = chunk;
          st->stream_chunk_state = chunk ? 1 : 3;
        } else if (st->stream_line_len == 0) {
          st->stream_chunk_state = 4;
          http_finish_file_resp(st, r);
          return 1;
        }
        st->stream_line_len = 0;
      } else if (c == '\r') {
        st->stream_line_cr = 1;
      } else if (c == '\n') {
        r->is_err = 1;
        r->as.err = http_err(st, "invalid chunk framing");
        return 1;
      } else {
        if (st->stream_line_len >= sizeof st->stream_line - 1) {
          r->is_err = 1;
          r->as.err = http_err(st, "chunk line too large");
          return 1;
        }
        st->stream_line[st->stream_line_len++] = c;
      }
    } else if (st->stream_chunk_state == 1) {
      uint64_t left = st->stream_chunk_remaining;
      size_t take = len - i;
      if ((uint64_t)take > left) take = (size_t)left;
      if (take && !http_stream_write(st, data + i, take)) {
        r->is_err = 1;
        r->as.err = http_err(st, "cannot write output file");
        return 1;
      }
      i += take;
      st->stream_chunk_remaining -= take;
      if (st->stream_chunk_remaining == 0) {
        st->stream_chunk_state = 2;
        st->stream_chunk_crlf = 0;
      }
    } else if (st->stream_chunk_state == 2) {
      char wanted = st->stream_chunk_crlf == 0 ? '\r' : '\n';
      if (data[i++] != wanted) {
        r->is_err = 1;
        r->as.err = http_err(st, "invalid chunk framing");
        return 1;
      }
      if (++st->stream_chunk_crlf == 2) st->stream_chunk_state = 0;
    } else if (st->stream_chunk_state == 4) {
      break;
    }
  }
  if (eof) {
    r->is_err = 1;
    r->as.err = http_err(st, "response ended before final chunk");
    return 1;
  }
  r->retry = 1;
  return 1;
}

static int http_stream_feed(HttpSt *st, const char *data, size_t len, int eof,
                            NetResult *r) {
  size_t hdr, body_off = 0, body_len = 0;
  if (!st->stream_headers_done) {
    if (st->total > HE_HEADER_MAX + 4096u || len > HE_HEADER_MAX + 4096u - st->total) {
      r->is_err = 1;
      r->as.err = http_err(st, "response headers too large");
      return 1;
    }
    if (st->total + len + 1 > st->acc_cap) {
      size_t cap = st->total + len + 1;
      char *next = (char *)sz_alloc(cap);
      if (st->total) memcpy(next, st->acc, st->total);
      sz_free(st->acc);
      st->acc = next;
      st->acc_cap = cap;
    }
    if (len) memcpy(st->acc + st->total, data, len);
    st->total += len;
    st->acc[st->total] = 0;
    hdr = http_hdr_len(st->acc, st->total);
    if (!hdr) {
      if (st->total > HE_HEADER_MAX) {
        r->is_err = 1;
        r->as.err = http_err(st, "response headers too large");
        return 1;
      }
      if (eof) {
        r->is_err = 1;
        r->as.err = http_err(st, "malformed response headers");
        return 1;
      }
      r->retry = 1;
      return 1;
    }
    st->stream_status = http_status_code(st->acc, hdr);
    if (st->stream_status < 0) {
      r->is_err = 1;
      r->as.err = http_err(st, "malformed response");
      return 1;
    }
    if (hdr > HE_HEADER_MAX) {
      r->is_err = 1;
      r->as.err = http_err(st, "response headers too large");
      return 1;
    }
    if (http_header_present(st->acc, hdr, "Transfer-Encoding")) {
      if (!http_header_value_is(st->acc, hdr, "Transfer-Encoding", "chunked")) {
        r->is_err = 1;
        r->as.err = http_err(st, "unsupported transfer encoding");
        return 1;
      }
      st->stream_chunked = 1;
    }
    if (http_header_present(st->acc, hdr, "Content-Length")) {
      if (!http_content_length_stream(st->acc, hdr, &st->stream_expected)) {
        r->is_err = 1;
        r->as.err = http_err(st, "malformed response");
        return 1;
      }
      st->stream_has_length = 1;
    }
    if (st->stream_chunked && st->stream_has_length) {
      r->is_err = 1;
      r->as.err = http_err(st, "conflicting response length");
      return 1;
    }
    st->stream_headers = http_parse_headers(st->acc, hdr);
    st->stream_headers_done = 1;
    body_off = hdr;
    body_len = st->total - hdr;
    if (!st->stream_chunked && body_len > st->stream_expected && st->stream_has_length) {
      r->is_err = 1;
      r->as.err = http_err(st, "response exceeds content length");
      return 1;
    }
    if (st->stream_chunked) {
      http_stream_chunks(st, st->acc + body_off, body_len, eof, r);
      return 1;
    }
    if (body_len && !http_stream_write(st, st->acc + body_off, body_len)) {
      r->is_err = 1;
      r->as.err = http_err(st, "cannot write output file");
      return 1;
    }
    sz_free(st->acc);
    st->acc = NULL;
    st->acc_cap = st->total = 0;
  } else if (st->stream_chunked) {
    http_stream_chunks(st, data, len, eof, r);
    return 1;
  } else if (len && !http_stream_write(st, data, len)) {
    r->is_err = 1;
    r->as.err = http_err(st, "cannot write output file");
    return 1;
  }
  if (st->stream_has_length && st->stream_bytes == st->stream_expected) {
    http_finish_file_resp(st, r);
    return 1;
  }
  if (st->stream_has_length && st->stream_bytes > st->stream_expected) {
    r->is_err = 1;
    r->as.err = http_err(st, "response exceeds content length");
    return 1;
  }
  if (eof) {
    if (st->stream_has_length) {
      r->is_err = 1;
      r->as.err = http_err(st, "response ended before content length");
      return 1;
    }
    http_finish_file_resp(st, r);
    return 1;
  }
  r->retry = 1;
  return 1;
}

static char *http_format_resp(int64_t status, SzMap *headers, const char *data,
                              size_t len, int head, size_t *out_len) {
  SzList *rows;
  SzList *it;
  size_t extra = 0;
  size_t cap;
  size_t hn;
  char *buf;
  char *p;
  const char *reason;
  if (status < 100 || status > 599)
    return NULL;
  if (head)
    len = 0;
  reason = http_reason((int)status);
  rows = sz_map_to_list(headers);
  for (it = rows; it && !sz_list_is_empty(it); it = sz_list_tail(it)) {
    SzPair *kv = (SzPair *)sz_list_head(it);
    const char *name =
        kv && kv->left ? sz_string_cstr((SzString *)kv->left) : "";
    const char *val =
        kv && kv->right ? sz_string_cstr((SzString *)kv->right) : "";
    if (sz_net_http_header_skip(name))
      continue;
    if (!sz_net_http_header_valid(name, val)) {
      sz_release(rows);
      return NULL;
    }
    extra += strlen(name) + 2 + strlen(val) + 2;
  }
  cap = 128 + extra + len;
  buf = (char *)sz_alloc(cap + 1);
  hn = (size_t)snprintf(buf, cap + 1,
                        "HTTP/1.0 %d %s\r\nContent-Length: %zu\r\n"
                        "Connection: close\r\n",
                        (int)status, reason, len);
  p = buf + hn;
  for (it = rows; it && !sz_list_is_empty(it); it = sz_list_tail(it)) {
    SzPair *kv = (SzPair *)sz_list_head(it);
    const char *name =
        kv && kv->left ? sz_string_cstr((SzString *)kv->left) : "";
    const char *val =
        kv && kv->right ? sz_string_cstr((SzString *)kv->right) : "";
    size_t n;
    if (sz_net_http_header_skip(name))
      continue;
    n = (size_t)snprintf(p, (size_t)(buf + cap + 1 - p), "%s: %s\r\n", name,
                         val);
    p += n;
  }
  sz_release(rows);
  memcpy(p, "\r\n", 2);
  p += 2;
  if (len)
    memcpy(p, data ? data : "", len);
  p += len;
  *p = '\0';
  if (out_len)
    *out_len = (size_t)(p - buf);
  return buf;
}

/* 1 = r is final (ok or err). 0 = retry. eof = connection closed. */
static int http_try_complete(HttpSt *st, NetResult *r, int eof) {
  size_t hdr;
  int status;
  size_t clen = 0;
  int has_cl;
  size_t body_off;
  size_t body_got;
  if (!st->acc || st->total == 0) {
    if (eof) {
      r->is_err = 1;
      r->as.err = http_err(st, "malformed response");
      return 1;
    }
    return 0;
  }
  hdr = http_hdr_len(st->acc, st->total);
  if (hdr == 0) {
    if (eof) {
      r->is_err = 1;
      r->as.err = http_err(st, "malformed response");
      return 1;
    }
    return 0;
  }
  status = http_status_code(st->acc, hdr);
  if (status < 0) {
    r->is_err = 1;
    r->as.err = http_err(st, "malformed response");
    return 1;
  }
  if (http_header_present(st->acc, hdr, "Transfer-Encoding")) {
    r->is_err = 1;
    r->as.err = http_err(st, "chunked encoding unsupported");
    return 1;
  }
  if (strcmp(st->method, "HEAD") == 0) {
    http_finish_resp(st, r, status, hdr, "", 0);
    return 1;
  }
  has_cl = 0;
  if (http_header_present(st->acc, hdr, "Content-Length")) {
    if (!http_content_length(st->acc, hdr, &clen)) {
      r->is_err = 1;
      r->as.err = http_err(st, "malformed response");
      return 1;
    }
    has_cl = 1;
  }
  body_off = hdr;
  body_got = st->total > body_off ? st->total - body_off : 0;
  if (body_got > HE_BODY_MAX) {
    r->is_err = 1;
    r->as.err = http_err(st, "response too large");
    return 1;
  }
  if (has_cl) {
    if (body_got >= clen) {
      http_finish_resp(st, r, status, hdr, st->acc + body_off, clen);
      return 1;
    }
    if (eof) {
      r->is_err = 1;
      r->as.err = http_err(st, "malformed response");
      return 1;
    }
    return 0;
  }
  if (eof) {
    http_finish_resp(st, r, status, hdr, st->acc + body_off, body_got);
    return 1;
  }
  return 0;
}

static void *http_read(void *env) {
  HttpSt *st = (HttpSt *)env;
  NetResult *r = (NetResult *)rc_box_zero(sizeof(NetResult));
  char buf[4096];
  ssize_t n;

  if (st->ssl) {
    n = SSL_read(st->ssl, buf, (int)sizeof buf);
    if (n <= 0) {
      int want = http_tls_want(st->ssl, (int)n);
      int e = SSL_get_error(st->ssl, (int)n);
      if (want) {
        if (sz_clock_monotonic_ms_sync() >= st->read_deadline_ms) {
          r->is_err = 1;
          r->as.err = http_err(st, "read timed out");
          return r;
        }
        st->tls_want = want;
        r->retry = 1;
        return r;
      }
      if (e == SSL_ERROR_ZERO_RETURN || n == 0) {
        n = 0;
      } else {
        r->is_err = 1;
        r->as.err = http_err(st, "read failed");
        return r;
      }
    } else
      st->tls_want = 0;
  } else {
    n = read(st->fd, buf, sizeof buf);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (sz_clock_monotonic_ms_sync() >= st->read_deadline_ms) {
        r->is_err = 1;
        r->as.err = http_err(st, "read timed out");
        return r;
      }
      r->retry = 1;
      return r;
    }
    if (n < 0) {
      r->is_err = 1;
      r->as.err = http_err(st, "read failed");
      return r;
    }
  }
  if (st->stream_mode) {
    if (n > 0)
      st->read_deadline_ms = 0;
    http_stream_feed(st, n > 0 ? buf : NULL, n > 0 ? (size_t)n : 0, n == 0, r);
    return r;
  }
  if (n > 0) {
    size_t add = (size_t)n;
    size_t need;
    if (st->total >= HE_RESP_MAX || add > HE_RESP_MAX - st->total) {
      r->is_err = 1;
      r->as.err = http_err(st, "response too large");
      return r;
    }
    need = st->total + add + 1;
    if (need > st->acc_cap) {
      size_t cap = st->acc_cap ? st->acc_cap : 1;
      char *nacc;
      while (cap < need) {
        if (cap > SIZE_MAX / 2) {
          cap = need;
          break;
        }
        cap *= 2;
      }
      nacc = (char *)sz_alloc(cap);
      if (st->total)
        memcpy(nacc, st->acc, st->total);
      memcpy(nacc + st->total, buf, add);
      st->total += add;
      nacc[st->total] = '\0';
      sz_free(st->acc);
      st->acc = nacc;
      st->acc_cap = cap;
    } else {
      memcpy(st->acc + st->total, buf, add);
      st->total += add;
      st->acc[st->total] = '\0';
    }
    if (http_try_complete(st, r, 0))
      return r;
    r->retry = 1;
    return r;
  }
  if (http_try_complete(st, r, 1))
    return r;
  r->is_err = 1;
  r->as.err = http_err(st, "malformed response");
  return r;
}

static SzIo *http_poll_write(void *value, void *env);
static SzIo *http_poll_read(void *value, void *env);

static SzIo *http_yield_reconnect(void *value, void *env);
static SzIo *http_yield_connected(void *value, void *env);

static SzIo *http_unwrap_write(void *value, void *env) {
  HttpSt *st = (HttpSt *)env;
  NetResult *r = (NetResult *)value;
  if (r && r->retry) {
    sz_release(r);
    if (st->fd < 0 && st->fd4 < 0 && st->fd6 < 0)
      return fm_drop(sz_io_sleep_ms(1), http_yield_reconnect, st);
    return http_poll_write(NULL, st);
  }
  return unwrap_net(value, NULL);
}

static SzIo *http_yield_reconnect(void *value, void *env) {
  (void)value;
  return fm_drop(sz_io_delay(http_tcp_connect, env), http_yield_connected, env);
}

static SzIo *http_yield_connected(void *value, void *env) {
  HttpSt *st = (HttpSt *)env;
  NetResult *r = (NetResult *)value;
  if (r && r->retry) {
    sz_release(r);
    return fm_drop(sz_io_sleep_ms(1), http_yield_reconnect, st);
  }
  if (!r || r->is_err)
    return unwrap_net(value, NULL);
  sz_release(r);
  return http_poll_write(NULL, st);
}

static SzIo *http_unwrap_read(void *value, void *env) {
  HttpSt *st = (HttpSt *)env;
  NetResult *r = (NetResult *)value;
  if (r && r->retry) {
    sz_release(r);
    return http_poll_read(NULL, st);
  }
  return unwrap_net(value, NULL);
}

static SzIo *http_after_write_poll(void *value, void *env) {
  HttpSt *st = (HttpSt *)env;
  (void)value;
  return fm_drop(sz_io_delay(http_check_write, st), http_unwrap_write, st);
}

static SzIo *handle_drop(SzIo *inner, SzErrorHandler handler, void *env) {
  SzIo *io = sz_io_handle_error_with(inner, handler, env);
  sz_release(inner);
  return io;
}

static SzIo *http_poll_write(void *value, void *env) {
  HttpSt *st = (HttpSt *)env;
  SzIo *ready;
  (void)value;
  if (st->fd >= 0) {
    if (st->tcp_up && st->tls && !st->tls_up && st->tls_want == 1)
      ready = sz_io_poll_readable(st->fd);
    else if (st->ssl && st->tls_want == 1)
      ready = sz_io_poll_readable(st->fd);
    else
      ready = sz_io_poll_writable(st->fd);
  } else if (st->he_wait4 && st->fd6 >= 0 && st->fd4 < 0) {
    int64_t delay = st->he_v4_at_ms - sz_clock_monotonic_ms_sync();
    if (delay < 1) {
      he_start_v4(st);
      if (st->fd4 >= 0 && st->fd6 >= 0)
        ready = race_drop(sz_io_poll_writable(st->fd4), sz_io_poll_writable(st->fd6));
      else if (st->fd6 >= 0)
        ready = sz_io_poll_writable(st->fd6);
      else
        ready = sz_io_poll_writable(st->fd4);
    } else
      ready = race_drop(sz_io_poll_writable(st->fd6), sz_io_sleep_ms(delay));
  } else if (st->fd4 >= 0 && st->fd6 >= 0)
    ready = race_drop(sz_io_poll_writable(st->fd4), sz_io_poll_writable(st->fd6));
  else if (st->fd6 >= 0)
    ready = sz_io_poll_writable(st->fd6);
  else
    ready = sz_io_poll_writable(st->fd4);
  {
    int64_t dl = st->tcp_up ? st->write_deadline_ms : st->connect_deadline_ms;
    int64_t left = dl - sz_clock_monotonic_ms_sync();
    if (left < 1)
      left = 1;
    ready = race_drop(ready, sz_io_sleep_ms(left));
  }
  return fm_drop(ready, http_after_write_poll, st);
}

static SzIo *http_after_read_poll(void *value, void *env) {
  HttpSt *st = (HttpSt *)env;
  (void)value;
  return fm_drop(sz_io_delay(http_read, st), http_unwrap_read, st);
}

static SzIo *http_poll_read(void *value, void *env) {
  HttpSt *st = (HttpSt *)env;
  SzIo *ready;
  int64_t left;
  (void)value;
  if (st->read_deadline_ms == 0)
    st->read_deadline_ms = sz_clock_monotonic_ms_sync() + st->read_wait_ms;
  left = st->read_deadline_ms - sz_clock_monotonic_ms_sync();
  if (left < 1)
    left = 1;
  if (st->ssl && st->tls_want == 2)
    ready = race_drop(sz_io_poll_writable(st->fd), sz_io_sleep_ms(left));
  else
    ready = race_drop(sz_io_poll_readable(st->fd), sz_io_sleep_ms(left));
  return fm_drop(ready, http_after_read_poll, st);
}

static SzIo *http_finish(void *body, void *env) {
  http_free((HttpSt *)env);
  return pure_drop(body);
}

static SzIo *http_poll_dns(void *value, void *env);

static SzIo *http_unwrap_dns(void *value, void *env) {
  HttpSt *st = (HttpSt *)env;
  NetResult *r = (NetResult *)value;
  if (r && r->retry) {
    sz_release(r);
    return http_poll_dns(NULL, st);
  }
  return unwrap_net(value, NULL);
}

static SzIo *http_after_dns_poll(void *value, void *env) {
  HttpSt *st = (HttpSt *)env;
  (void)value;
  return fm_drop(sz_io_delay(http_dns_recv, st), http_unwrap_dns, st);
}

static SzIo *http_poll_dns(void *value, void *env) {
  HttpSt *st = (HttpSt *)env;
  SzIo *ready;
  int64_t left;
  (void)value;
  left = st->dns_deadline_ms - sz_clock_monotonic_ms_sync();
  if (left < 1)
    left = 1;
  ready = race_drop(sz_io_poll_readable(st->dns_fd), sz_io_sleep_ms(left));
  return fm_drop(ready, http_after_dns_poll, st);
}

static SzIo *http_connect_unwrap(void *value, void *env);
static SzIo *http_connect_again(void *value, void *env);

static SzIo *http_connect_again(void *value, void *env) {
  (void)value;
  return fm_drop(sz_io_delay(http_tcp_connect, env), http_connect_unwrap, env);
}

static SzIo *http_connect_unwrap(void *value, void *env) {
  HttpSt *st = (HttpSt *)env;
  NetResult *r = (NetResult *)value;
  if (r && r->retry) {
    sz_release(r);
    return fm_drop(sz_io_sleep_ms(1), http_connect_again, st);
  }
  return unwrap_net(value, NULL);
}

static SzIo *http_after_resolved(void *value, void *env) {
  HttpSt *st = (HttpSt *)env;
  (void)value;
  return fm_drop(sz_io_delay(http_tcp_connect, st), http_connect_unwrap, st);
}

static SzIo *http_after_start(void *value, void *env) {
  HttpSt *st = (HttpSt *)env;
  NetResult *r = (NetResult *)value;
  if (!r || r->is_err)
    return unwrap_net(value, NULL);
  sz_release(r);
  if (st->dns_fd >= 0)
    return fm_drop(http_poll_dns(NULL, st), http_after_resolved, st);
  return http_after_resolved(NULL, st);
}

static SzIo *http_after_connect(void *value, void *env) {
  HttpSt *st = (HttpSt *)env;
  SzIo *io;
  (void)value;
  io = http_poll_write(NULL, st);
  io = fm_drop(io, http_poll_read, st);
  return fm_drop(io, http_finish, st);
}

#if defined(__APPLE__)
__attribute__((weak))
#endif
SzIo *sz_net_live_http_req(const char *method, SzString *url, SzMap *headers,
                         SzString *body) {
  HttpSt *st;
  SzIo *io;
  st = (HttpSt *)sz_rc_alloc(sizeof(HttpSt), SZ_RC_BOX);
  memset(st, 0, sizeof(HttpSt));
  sz_retain(url);
  st->url = url;
  st->req_headers = headers;
  st->read_wait_ms = sz_net_http_wait_ms(headers, HE_READ_MS);
  sz_retain(headers);
  if (body) {
    sz_retain(body);
    st->req_body = body;
  }
  strncpy(st->method, method, sizeof st->method - 1);
  st->fd = -1;
  st->fd4 = -1;
  st->fd6 = -1;
  st->dns_fd = -1;
  st->stream_fd = -1;
  io = fm_drop(sz_io_delay(http_start, st), http_after_start, st);
  io = fm_drop(io, http_after_connect, st);
  {
    SzIo *fin = sz_io_delay(http_cleanup, st);
    SzIo *ens = sz_io_ensure(io, fin);
    sz_release(io);
    sz_release(fin);
    sz_release(st);
    return ens;
  }
}

#if defined(__APPLE__)
__attribute__((weak))
#endif
SzIo *sz_net_live_http_get_to_file(SzString *url, SzMap *headers, SzString *path) {
  HttpSt *st;
  SzIo *io;
  st = (HttpSt *)sz_rc_alloc(sizeof(HttpSt), SZ_RC_BOX);
  memset(st, 0, sizeof(HttpSt));
  sz_retain(url);
  st->url = url;
  sz_retain(path);
  st->stream_path = path;
  st->stream_mode = 1;
  st->req_headers = headers;
  sz_retain(headers);
  st->read_wait_ms = sz_net_http_wait_ms(headers, 30000);
  memcpy(st->method, "GET", 4);
  st->fd = st->fd4 = st->fd6 = st->dns_fd = st->stream_fd = -1;
  io = fm_drop(sz_io_delay(http_start, st), http_after_start, st);
  io = fm_drop(io, http_after_connect, st);
  {
    SzIo *fin = sz_io_delay(http_cleanup, st);
    SzIo *ens = sz_io_ensure(io, fin);
    sz_release(io);
    sz_release(fin);
    sz_release(st);
    return ens;
  }
}

/* HTTP/1.0 server. Listen and conn fds are nonblocking. Live bind is
 * 0.0.0.0 and/or ::. TestRuntime uses a per-port mailbox. Read and
 * write wait at most 1000ms. Error code 6. serveOnce is one request.
 * serve keeps listen (n<=0 forever live, or until the TestRuntime queue
 * is empty). The handler receives (path, method, headers, body) and returns
 * (status, headers, body). HEAD writes no body. */

typedef struct ServeSt {
  int64_t port;
  int64_t left; /* >0 remaining; <=0 forever (TESTRT drains the queue) */
  int listen_fd;
  int listen6_fd;
  int conn_fd;
  int tls;
  int tls_up;
  int tls_want; /* 1 readable, 2 writable */
  SSL *ssl;
  SzCont handler;
  void *henv;
  void *body;
  char *wbuf;
  size_t wlen;
  char rbuf[65536];
  size_t rlen;
  size_t woff;
  int64_t req_deadline_ms;
  int64_t write_deadline_ms;
  int head_resp;
  char method[16];
  void *vreq_done; /* SzDeferred* for a virtual client; NULL for inject */
  SSL_CTX *app_ctx; /* owned; NULL uses the process cert */
  char *cert_path;
  char *key_path;
} ServeSt;

static SSL_CTX *g_serve_ssl_ctx;

static X509 *serve_self_signed(EVP_PKEY *pkey) {
  X509 *cert;
  X509_NAME *name;
  X509_EXTENSION *ext;
  X509V3_CTX v3;
  if (!pkey)
    return NULL;
  cert = X509_new();
  if (!cert)
    return NULL;
  if (X509_set_version(cert, 2) != 1)
    goto fail;
  if (!ASN1_INTEGER_set(X509_get_serialNumber(cert), 1))
    goto fail;
  if (!X509_gmtime_adj(X509_get_notBefore(cert), 0))
    goto fail;
  if (!X509_gmtime_adj(X509_get_notAfter(cert), 60 * 60 * 24 * 365))
    goto fail;
  if (X509_set_pubkey(cert, pkey) != 1)
    goto fail;
  name = X509_get_subject_name(cert);
  if (!X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                  (unsigned char *)"localhost", -1, -1, 0))
    goto fail;
  if (X509_set_issuer_name(cert, name) != 1)
    goto fail;
  X509V3_set_ctx_nodb(&v3);
  X509V3_set_ctx(&v3, cert, cert, NULL, NULL, 0);
  ext = X509V3_EXT_conf_nid(NULL, &v3, NID_subject_alt_name,
                            "DNS:localhost,IP:127.0.0.1,IP:::1");
  if (!ext)
    goto fail;
  if (X509_add_ext(cert, ext, -1) != 1) {
    X509_EXTENSION_free(ext);
    goto fail;
  }
  X509_EXTENSION_free(ext);
  if (X509_sign(cert, pkey, EVP_sha256()) <= 0)
    goto fail;
  return cert;
fail:
  X509_free(cert);
  return NULL;
}

static SSL_CTX *serve_ssl_ctx(void) {
  EVP_PKEY *pkey;
  X509 *cert;
  if (g_serve_ssl_ctx)
    return g_serve_ssl_ctx;
  pkey = EVP_EC_gen("prime256v1");
  if (!pkey)
    return NULL;
  cert = serve_self_signed(pkey);
  if (!cert) {
    EVP_PKEY_free(pkey);
    return NULL;
  }
  g_serve_ssl_ctx = SSL_CTX_new(TLS_server_method());
  if (!g_serve_ssl_ctx ||
      SSL_CTX_set_min_proto_version(g_serve_ssl_ctx, TLS1_2_VERSION) != 1 ||
      SSL_CTX_use_certificate(g_serve_ssl_ctx, cert) != 1 ||
      SSL_CTX_use_PrivateKey(g_serve_ssl_ctx, pkey) != 1 ||
      SSL_CTX_check_private_key(g_serve_ssl_ctx) != 1) {
    SSL_CTX_free(g_serve_ssl_ctx);
    g_serve_ssl_ctx = NULL;
    X509_free(cert);
    EVP_PKEY_free(pkey);
    return NULL;
  }
  X509_free(cert);
  EVP_PKEY_free(pkey);
  return g_serve_ssl_ctx;
}

static char *serve_path_dup(SzString *s) {
  if (!s)
    return NULL;
  return sz_strdup(sz_string_cstr(s));
}

/* Load one PEM cert chain and one PEM key. Fail on an empty path, a bad
 * file, or a key that does not match the cert. */
static int serve_load_app_ctx(ServeSt *st) {
  SSL_CTX *ctx;
  if (!st || !st->cert_path || !st->key_path || st->cert_path[0] == '\0' ||
      st->key_path[0] == '\0')
    return 0;
  if (st->app_ctx)
    return 1;
  ctx = SSL_CTX_new(TLS_server_method());
  if (!ctx)
    return 0;
  if (SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) != 1 ||
      SSL_CTX_use_certificate_chain_file(ctx, st->cert_path) != 1 ||
      SSL_CTX_use_PrivateKey_file(ctx, st->key_path, SSL_FILETYPE_PEM) != 1 ||
      SSL_CTX_check_private_key(ctx) != 1) {
    SSL_CTX_free(ctx);
    return 0;
  }
  st->app_ctx = ctx;
  return 1;
}

static void serve_close_conn(ServeSt *st) {
  if (!st)
    return;
  if (st->ssl) {
    SSL_free(st->ssl);
    st->ssl = NULL;
  }
  st->tls_up = 0;
  st->tls_want = 0;
  if (st->conn_fd >= 0) {
    close(st->conn_fd);
    st->conn_fd = -1;
  }
}

static void serve_close_fds(ServeSt *st) {
  if (!st)
    return;
  serve_close_conn(st);
  if (st->listen_fd >= 0) {
    close(st->listen_fd);
    st->listen_fd = -1;
  }
  if (st->listen6_fd >= 0) {
    close(st->listen6_fd);
    st->listen6_fd = -1;
  }
}

/* Close listen/conn fds and drop body/handler env. A second call is a no-op.
 * Cancel and success both run this through IO.ensure. */
static void serve_free(ServeSt *st) {
  if (!st)
    return;
  if (st->vreq_done) {
    SzError *err = sz_error_new(6, "Net.serve: cancelled");
    sz_deferred_fail_now((SzDeferred *)st->vreq_done, err);
    sz_release(err);
    sz_release(st->vreq_done);
    st->vreq_done = NULL;
  }
  sz_testrt_net_cancel_accept(st->port);
  sz_testrt_net_fail_mailbox(st->port, NULL);
  serve_close_fds(st);
  if (st->app_ctx) {
    SSL_CTX_free(st->app_ctx);
    st->app_ctx = NULL;
  }
  sz_free(st->cert_path);
  st->cert_path = NULL;
  sz_free(st->key_path);
  st->key_path = NULL;
  sz_free(st->wbuf);
  st->wbuf = NULL;
  st->wlen = 0;
  sz_release(st->body);
  st->body = NULL;
  sz_release(st->henv);
  st->henv = NULL;
}

static void *serve_cleanup(void *env) {
  serve_free((ServeSt *)env);
  return NULL;
}

static int parse_http_req_line(const char *req, char *method, size_t method_sz,
                              char *path, size_t path_sz) {
  const char *sp;
  const char *end;
  size_t mn;
  size_t n;
  if (!req || !method || !path || method_sz < 2 || path_sz < 2)
    return 0;
  sp = strchr(req, ' ');
  if (!sp)
    return 0;
  mn = (size_t)(sp - req);
  if (mn == 0 || mn + 1 > method_sz)
    return 0;
  memcpy(method, req, mn);
  method[mn] = '\0';
  if (strcmp(method, "GET") != 0 && strcmp(method, "POST") != 0 &&
      strcmp(method, "PUT") != 0 && strcmp(method, "PATCH") != 0 &&
      strcmp(method, "DELETE") != 0 && strcmp(method, "HEAD") != 0)
    return 0;
  sp++;
  end = strchr(sp, ' ');
  if (!end)
    end = strstr(sp, "\r\n");
  if (!end)
    return 0;
  n = (size_t)(end - sp);
  if (n == 0 || n + 1 > path_sz)
    return 0;
  memcpy(path, sp, n);
  path[n] = '\0';
  return 1;
}

static SzPair *pack_http_tuple(const char *path, const char *method,
                              SzMap *headers, const char *body, size_t blen) {
  SzString *ps = sz_string_from_cstr(path ? path : "/");
  SzString *ms = sz_string_from_cstr(method ? method : "GET");
  SzString *bs = sz_string_from_bytes(body ? body : "", blen);
  SzPair *payload = sz_pair_new(headers, bs);
  SzPair *inner = sz_pair_new(ms, payload);
  sz_release(payload);
  SzPair *outer = sz_pair_new(ps, inner);
  sz_release(ps);
  sz_release(ms);
  sz_release(bs);
  sz_release(inner);
  return outer;
}

static void serve_v4_addr(int port, struct sockaddr_in *addr) {
  memset(addr, 0, sizeof *addr);
  addr->sin_family = AF_INET;
  addr->sin_port = htons((uint16_t)port);
  addr->sin_addr.s_addr = htonl(INADDR_ANY);
}

static int serve_bind_v4(int port) {
  struct sockaddr_in addr;
  int fd;
  int one = 1;
  fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  serve_v4_addr(port, &addr);
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 ||
      listen(fd, 16) != 0 || set_nonblock(fd) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

int sz_net_test_serve_v4_is_any(void) {
  struct sockaddr_in addr;
  serve_v4_addr(1, &addr);
  return addr.sin_addr.s_addr == htonl(INADDR_ANY);
}

static int serve_bind_v6(int port) {
  struct sockaddr_in6 addr;
  int fd;
  int one = 1;
  fd = socket(AF_INET6, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef IPV6_V6ONLY
  setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one);
#endif
  memset(&addr, 0, sizeof addr);
  addr.sin6_family = AF_INET6;
#ifdef __APPLE__
  addr.sin6_len = (uint8_t)sizeof(addr);
#endif
  addr.sin6_port = htons((uint16_t)port);
  addr.sin6_addr = in6addr_any;
  if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 ||
      listen(fd, 16) != 0 || set_nonblock(fd) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static int serve_accept_wait(int err) {
  return err == EAGAIN || err == EWOULDBLOCK || err == ECONNABORTED ||
         err == EINTR;
}

static void *serve_ensure_listen(void *env) {
  ServeSt *st = (ServeSt *)env;
  NetResult *r = (NetResult *)rc_box_zero(sizeof(NetResult));
  int port;

  if (st->port < 1 || st->port > 65535) {
    r->is_err = 1;
    r->as.err = sz_error_new(6, "Net.serve: port must be 1..65535");
    return r;
  }
  if (sz_testrt_net_is_fake()) {
    r->is_err = 0;
    return r;
  }
  port = (int)st->port;
  if (st->listen_fd >= 0 || st->listen6_fd >= 0) {
    r->is_err = 0;
    return r;
  }
  if (st->cert_path || st->key_path) {
    if (!serve_load_app_ctx(st)) {
      r->is_err = 1;
      r->as.err = sz_error_new(6, "Net.serve: TLS cert failed");
      return r;
    }
  }
  {
    int fd4 = serve_bind_v4(port);
    int fd6 = serve_bind_v6(port);
    if (st->listen_fd >= 0)
      close(st->listen_fd);
    st->listen_fd = fd4;
    if (st->listen6_fd >= 0)
      close(st->listen6_fd);
    st->listen6_fd = fd6;
  }
  if (st->listen_fd < 0 && st->listen6_fd < 0) {
    serve_close_fds(st);
    r->is_err = 1;
    r->as.err = sz_error_new(6, "Net.serve: bind/listen failed");
    return r;
  }
  r->is_err = 0;
  return r;
}

static void *serve_accept(void *env) {
  ServeSt *st = (ServeSt *)env;
  NetResult *r = (NetResult *)rc_box_zero(sizeof(NetResult));
  int fd;
  int conn = -1;

  st->conn_fd = -1;
  st->rlen = 0;
  st->woff = 0;
  st->write_deadline_ms = 0;
  st->head_resp = 0;
  st->method[0] = '\0';
  if (st->ssl) {
    SSL_free(st->ssl);
    st->ssl = NULL;
  }
  st->tls_up = 0;
  st->tls_want = 0;

  /* Chosen at step time so SCUZZ_TESTRT=1 install in runtime_main is visible. */
  if (sz_testrt_net_is_fake()) {
    r->is_err = 1;
    r->as.err = sz_error_new(6, "Net.serve: fake accept uses mailbox");
    return r;
  }
  fd = st->listen_fd;
  if (fd < 0 && st->listen6_fd < 0) {
    r->is_err = 1;
    r->as.err = sz_error_new(6, "Net.serve: not listening");
    return r;
  }
  conn = fd >= 0 ? accept(fd, NULL, NULL) : -1;
  if (conn < 0 && st->listen6_fd >= 0 &&
      (fd < 0 || serve_accept_wait(errno)))
    conn = accept(st->listen6_fd, NULL, NULL);
  if (conn < 0) {
    if (serve_accept_wait(errno)) {
      r->retry = 1;
      return r;
    }
    r->is_err = 1;
    r->as.err = sz_error_new(6, "Net.serve: accept failed");
    return r;
  }
  if (set_nonblock(conn) != 0) {
    close(conn);
    r->is_err = 1;
    r->as.err = sz_error_new(6, "Net.serve: accept failed");
    return r;
  }
  {
    int snd = 4096;
    setsockopt(conn, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd);
#ifdef SO_NOSIGPIPE
    {
      int nosig = 1;
      setsockopt(conn, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof nosig);
    }
#endif
  }
  st->conn_fd = conn;
  st->req_deadline_ms = sz_clock_monotonic_ms_sync() + HE_REQ_MS;
  r->is_err = 0;
  return r;
}

static void *serve_read_req(void *env) {
  ServeSt *st = (ServeSt *)env;
  NetResult *r = (NetResult *)rc_box_zero(sizeof(NetResult));
  ssize_t n;
  char path[1024];
  char method[16];
  size_t hdr;
  size_t clen = 0;
  int has_cl;
  const char *body;
  size_t blen;

  if (st->ssl) {
    n = SSL_read(st->ssl, st->rbuf + st->rlen,
                 (int)(sizeof st->rbuf - 1 - st->rlen));
    if (n <= 0) {
      int want = http_tls_want(st->ssl, (int)n);
      if (want) {
        if (sz_clock_monotonic_ms_sync() >= st->req_deadline_ms) {
          r->is_err = 1;
          r->drop = 1;
          r->as.err = sz_error_new(6, "Net.serve: request timed out");
          return r;
        }
        st->tls_want = want;
        r->retry = 1;
        return r;
      }
      r->is_err = 1;
      r->drop = 1;
      r->as.err = sz_error_new(6, "Net.serve: expected HTTP request");
      return r;
    }
    st->tls_want = 0;
  } else {
    n = read(st->conn_fd, st->rbuf + st->rlen, sizeof st->rbuf - 1 - st->rlen);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (sz_clock_monotonic_ms_sync() >= st->req_deadline_ms) {
        r->is_err = 1;
        r->drop = 1;
        r->as.err = sz_error_new(6, "Net.serve: request timed out");
        return r;
      }
      r->retry = 1;
      return r;
    }
    if (n <= 0) {
      r->is_err = 1;
      r->drop = 1;
      r->as.err = sz_error_new(6, "Net.serve: expected HTTP request");
      return r;
    }
  }
  st->rlen += (size_t)n;
  st->rbuf[st->rlen] = '\0';
  hdr = http_hdr_len(st->rbuf, st->rlen);
  if (hdr == 0) {
    if (st->rlen + 1 >= sizeof st->rbuf) {
      r->is_err = 1;
      r->drop = 1;
      r->as.err = sz_error_new(6, "Net.serve: expected HTTP request");
      return r;
    }
    if (sz_clock_monotonic_ms_sync() >= st->req_deadline_ms) {
      r->is_err = 1;
      r->drop = 1;
      r->as.err = sz_error_new(6, "Net.serve: request timed out");
      return r;
    }
    r->retry = 1;
    return r;
  }
  if (!parse_http_req_line(st->rbuf, method, sizeof method, path, sizeof path)) {
    r->is_err = 1;
    r->drop = 1;
    r->as.err = sz_error_new(6, "Net.serve: expected HTTP request");
    return r;
  }
  has_cl = 0;
  if (http_header_present(st->rbuf, hdr, "Content-Length")) {
    if (!http_content_length(st->rbuf, hdr, &clen)) {
      r->is_err = 1;
      r->drop = 1;
      r->as.err = sz_error_new(6, "Net.serve: expected HTTP request");
      return r;
    }
    has_cl = 1;
  }
  if (has_cl && st->rlen < hdr + clen) {
    if (hdr + clen + 1 > sizeof st->rbuf) {
      r->is_err = 1;
      r->drop = 1;
      r->as.err = sz_error_new(6, "Net.serve: expected HTTP request");
      return r;
    }
    if (sz_clock_monotonic_ms_sync() >= st->req_deadline_ms) {
      r->is_err = 1;
      r->drop = 1;
      r->as.err = sz_error_new(6, "Net.serve: request timed out");
      return r;
    }
    r->retry = 1;
    return r;
  }
  body = st->rbuf + hdr;
  blen = has_cl ? clen : 0;
  /* parse_http_req_line whitelists the method. Copy with an explicit
   * terminator; strncpy leaves dst unterminated at the bound. */
  {
    size_t ml = strlen(method);
    if (ml >= sizeof st->method)
      ml = sizeof st->method - 1;
    memcpy(st->method, method, ml);
    st->method[ml] = '\0';
  }
  st->head_resp = strcmp(method, "HEAD") == 0;
  r->is_err = 0;
  SzMap *headers = http_parse_headers(st->rbuf, hdr);
  SzMap *normalized = sz_net_request_headers(headers);
  r->as.ok = pack_http_tuple(path, method, normalized, body, blen);
  sz_release(normalized);
  sz_release(headers);
  return r;
}

static void *serve_write_close(void *env) {
  ServeSt *st = (ServeSt *)env;
  NetResult *r = (NetResult *)rc_box_zero(sizeof(NetResult));
  ssize_t n;

  if (sz_testrt_net_is_fake()) {
    int64_t status = 0;
    SzMap *headers = NULL;
    SzString *payload = NULL;
    const char *data = "";
    void *resp;
    http_resp_parts(st->body, &status, &headers, &payload);
    (void)status;
    (void)headers;
    data = payload ? sz_string_cstr(payload) : "";
    sz_testrt_net_set_last_serve_body(data);
    if (st->vreq_done) {
      resp = st->body;
      if (!resp)
        resp = sz_net_http_resp(200, NULL, NULL);
      else
        sz_retain(resp);
      sz_deferred_complete_now((SzDeferred *)st->vreq_done, resp);
      sz_release(resp);
      sz_release(st->vreq_done);
      st->vreq_done = NULL;
    }
    r->is_err = 0;
    r->as.ok = NULL;
    return r;
  }

  if (!st->wbuf || st->conn_fd < 0) {
    r->is_err = 1;
    r->drop = 1;
    r->as.err = sz_error_new(6, "Net.serve: write failed");
    return r;
  }
  if (st->ssl) {
    n = SSL_write(st->ssl, st->wbuf + st->woff, (int)(st->wlen - st->woff));
    if (n <= 0) {
      int want = http_tls_want(st->ssl, (int)n);
      if (want) {
        if (sz_clock_monotonic_ms_sync() >= st->write_deadline_ms) {
          r->is_err = 1;
          r->drop = 1;
          r->as.err = sz_error_new(6, "Net.serve: write timed out");
          return r;
        }
        st->tls_want = want;
        r->retry = 1;
        return r;
      }
      r->is_err = 1;
      r->drop = 1;
      r->as.err = sz_error_new(6, "Net.serve: write failed");
      return r;
    }
    st->tls_want = 0;
  } else {
#ifdef MSG_NOSIGNAL
    n = send(st->conn_fd, st->wbuf + st->woff, st->wlen - st->woff, MSG_NOSIGNAL);
#else
    n = write(st->conn_fd, st->wbuf + st->woff, st->wlen - st->woff);
#endif
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (sz_clock_monotonic_ms_sync() >= st->write_deadline_ms) {
        r->is_err = 1;
        r->drop = 1;
        r->as.err = sz_error_new(6, "Net.serve: write timed out");
        return r;
      }
      r->retry = 1;
      return r;
    }
    if (n <= 0) {
      r->is_err = 1;
      r->drop = 1;
      r->as.err = sz_error_new(6, "Net.serve: write failed");
      return r;
    }
  }
  st->woff += (size_t)n;
  if (st->woff < st->wlen) {
    r->retry = 1;
    return r;
  }
  serve_close_conn(st);
  r->is_err = 0;
  r->as.ok = NULL;
  return r;
}

static SzIo *serve_poll_then_accept(void *value, void *env);
static SzIo *serve_poll_handshake(void *value, void *env);
static SzIo *serve_unwrap_handshake(void *value, void *env);
static SzIo *serve_poll_conn_read(void *value, void *env);
static SzIo *serve_poll_conn_write(void *value, void *env);
static SzIo *serve_after_path(void *path, void *env);

static SzIo *serve_unwrap_accept(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  NetResult *r = (NetResult *)value;
  if (r && r->retry) {
    sz_release(r);
    return serve_poll_then_accept(NULL, st);
  }
  return unwrap_net(value, NULL);
}

/* Drop is success of this round. serveOnce still fails. Do not start a nested
 * server here: that would leave serve_after_path on the stack. */
static SzIo *serve_drop_conn(ServeSt *st, SzError *err) {
  serve_close_conn(st);
  if (st->vreq_done) {
    sz_deferred_fail_now((SzDeferred *)st->vreq_done, err);
    sz_release(st->vreq_done);
    st->vreq_done = NULL;
  }
  if (st->left == 1)
    return fail_drop(err);
  sz_error_free(err);
  return pure_drop(NULL);
}

static SzIo *serve_path_from_net(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  SzIo *io = unwrap_net(value, NULL);
  return fm_drop(io, serve_after_path, st);
}

static SzIo *serve_unwrap_read(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  NetResult *r = (NetResult *)value;
  if (r && r->retry) {
    sz_release(r);
    if (st->ssl && SSL_pending(st->ssl) > 0)
      return fm_drop(sz_io_delay(serve_read_req, st), serve_unwrap_read, st);
    return serve_poll_conn_read(NULL, st);
  }
  if (r && r->drop) {
    SzError *err = r->as.err;
    r->as.err = NULL;
    sz_release(r);
    return serve_drop_conn(st, err);
  }
  return serve_path_from_net(value, st);
}

static SzIo *serve_unwrap_write(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  NetResult *r = (NetResult *)value;
  if (r && r->retry) {
    sz_release(r);
    return serve_poll_conn_write(NULL, st);
  }
  if (r && r->drop) {
    SzError *err = r->as.err;
    r->as.err = NULL;
    sz_release(r);
    return serve_drop_conn(st, err);
  }
  return unwrap_net(value, NULL);
}

static SzIo *serve_after_accept_poll(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  (void)value;
  return fm_drop(sz_io_delay(serve_accept, st), serve_unwrap_accept, st);
}

static SzIo *serve_poll_then_accept(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  SzIo *ready;
  (void)value;
  if (st->listen_fd >= 0 && st->listen6_fd >= 0)
    ready = race_drop(sz_io_poll_readable(st->listen_fd),
                       sz_io_poll_readable(st->listen6_fd));
  else if (st->listen6_fd >= 0)
    ready = sz_io_poll_readable(st->listen6_fd);
  else
    ready = sz_io_poll_readable(st->listen_fd);
  return fm_drop(ready, serve_after_accept_poll, st);
}

static SzIo *serve_after_conn_read_poll(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  (void)value;
  return fm_drop(sz_io_delay(serve_read_req, st), serve_unwrap_read, st);
}

static SzIo *serve_poll_conn_read(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  SzIo *ready;
  int64_t left;
  (void)value;
  left = st->req_deadline_ms - sz_clock_monotonic_ms_sync();
  if (left < 1)
    left = 1;
  if (st->ssl && st->tls_want == 2)
    ready = sz_io_poll_writable(st->conn_fd);
  else
    ready = sz_io_poll_readable(st->conn_fd);
  ready = race_drop(ready, sz_io_sleep_ms(left));
  return fm_drop(ready, serve_after_conn_read_poll, st);
}

static SzIo *serve_after_conn_write_poll(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  (void)value;
  return fm_drop(sz_io_delay(serve_write_close, st), serve_unwrap_write, st);
}

static SzIo *serve_poll_conn_write(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  SzIo *ready;
  int64_t left;
  (void)value;
  if (st->write_deadline_ms == 0)
    st->write_deadline_ms = sz_clock_monotonic_ms_sync() + HE_WRITE_MS;
  left = st->write_deadline_ms - sz_clock_monotonic_ms_sync();
  if (left < 1)
    left = 1;
  if (st->ssl && st->tls_want == 1)
    ready = sz_io_poll_readable(st->conn_fd);
  else
    ready = sz_io_poll_writable(st->conn_fd);
  ready = race_drop(ready, sz_io_sleep_ms(left));
  return fm_drop(ready, serve_after_conn_write_poll, st);
}

static SzIo *serve_after_vreq(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  SzPair *p = (SzPair *)value;
  void *path;
  if (!p)
    return sz_io_fail_cstr("Net.serve: null request");
  path = p->left;
  st->vreq_done = p->right;
  sz_retain(path);
  sz_retain(st->vreq_done);
  sz_release(p);
  return serve_after_path(path, st);
}

static void *serve_tls_accept(void *env) {
  ServeSt *st = (ServeSt *)env;
  NetResult *r = (NetResult *)rc_box_zero(sizeof(NetResult));
  SSL_CTX *ctx;
  int n;
  int want;
  if (!st->ssl) {
    ctx = st->app_ctx ? st->app_ctx : serve_ssl_ctx();
    if (!ctx) {
      r->is_err = 1;
      r->drop = 1;
      r->as.err = sz_error_new(6, "Net.serve: TLS failed");
      return r;
    }
    st->ssl = SSL_new(ctx);
    if (!st->ssl || SSL_set_fd(st->ssl, st->conn_fd) != 1) {
      r->is_err = 1;
      r->drop = 1;
      r->as.err = sz_error_new(6, "Net.serve: TLS failed");
      return r;
    }
    SSL_set_accept_state(st->ssl);
    SSL_set_mode(st->ssl, SSL_MODE_ENABLE_PARTIAL_WRITE |
                              SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  }
  n = SSL_accept(st->ssl);
  if (n == 1) {
    st->tls_up = 1;
    st->tls_want = 0;
    r->is_err = 0;
    return r;
  }
  want = http_tls_want(st->ssl, n);
  if (want) {
    if (sz_clock_monotonic_ms_sync() >= st->req_deadline_ms) {
      r->is_err = 1;
      r->drop = 1;
      r->as.err = sz_error_new(6, "Net.serve: TLS timed out");
      return r;
    }
    st->tls_want = want;
    r->retry = 1;
    return r;
  }
  r->is_err = 1;
  r->drop = 1;
  r->as.err = sz_error_new(6, "Net.serve: TLS failed");
  return r;
}

static SzIo *serve_after_handshake_poll(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  (void)value;
  return fm_drop(sz_io_delay(serve_tls_accept, st), serve_unwrap_handshake, st);
}

static SzIo *serve_poll_handshake(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  SzIo *ready;
  int64_t left;
  (void)value;
  left = st->req_deadline_ms - sz_clock_monotonic_ms_sync();
  if (left < 1)
    left = 1;
  if (st->tls_want == 2)
    ready = sz_io_poll_writable(st->conn_fd);
  else
    ready = sz_io_poll_readable(st->conn_fd);
  ready = race_drop(ready, sz_io_sleep_ms(left));
  return fm_drop(ready, serve_after_handshake_poll, st);
}

static SzIo *serve_unwrap_handshake(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  NetResult *r = (NetResult *)value;
  if (r && r->retry) {
    sz_release(r);
    return serve_poll_handshake(NULL, st);
  }
  if (r && r->drop) {
    SzError *err = r->as.err;
    r->as.err = NULL;
    sz_release(r);
    return serve_drop_conn(st, err);
  }
  {
    SzIo *io = unwrap_net(value, NULL);
    return fm_drop(io, serve_poll_conn_read, st);
  }
}

static SzIo *serve_after_listen(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  SzIo *io;
  (void)value;
  if (sz_testrt_net_is_fake())
    return fm_drop(sz_testrt_net_accept(st->port), serve_after_vreq, st);
  io = serve_poll_then_accept(NULL, st);
  if (st->tls)
    return fm_drop(io, serve_poll_handshake, st);
  return fm_drop(io, serve_poll_conn_read, st);
}

static SzIo *serve_after_write(void *value, void *env) {
  ServeSt *st = (ServeSt *)env;
  (void)value;
  if (st->left > 0)
    st->left--;
  return pure_drop(NULL);
}

static SzIo *serve_after_body(void *body, void *env) {
  ServeSt *st = (ServeSt *)env;
  int64_t status = 0;
  SzMap *headers = NULL;
  SzString *payload = NULL;
  const char *data;
  size_t len;
  sz_release(st->body);
  st->body = body;
  st->woff = 0;
  sz_free(st->wbuf);
  st->wbuf = NULL;
  st->wlen = 0;
  if (!http_resp_parts(body, &status, &headers, &payload))
    return serve_drop_conn(st, sz_error_new(6, "Net.serve: expected HTTP response"));
  data = payload ? sz_string_cstr(payload) : "";
  len = payload ? (size_t)sz_string_len(payload) : 0;
  if (sz_testrt_net_is_fake())
    return fm_drop(sz_io_delay(serve_write_close, st), unwrap_net, NULL);
  st->wbuf = http_format_resp(status, headers, data, len, st->head_resp, &st->wlen);
  if (!st->wbuf)
    return serve_drop_conn(st, sz_error_new(6, "Net.serve: invalid HTTP response"));
  return serve_poll_conn_write(NULL, st);
}

static SzIo *serve_on_handler_err(SzError *err, void *env) {
  return serve_drop_conn((ServeSt *)env, err);
}

static SzIo *serve_after_path(void *path, void *env) {
  ServeSt *st = (ServeSt *)env;
  SzIo *io;
  if (!path)
    return pure_drop(NULL);
  io = st->handler(path, st->henv);
  sz_release(path);
  io = fm_drop(io, serve_after_body, st);
  io = fm_drop(io, serve_after_write, st);
  return handle_drop(io, serve_on_handler_err, st);
}

static SzIo *serve_one(ServeSt *st) {
  SzIo *prog = fm_drop(sz_io_delay(serve_ensure_listen, st), unwrap_net, NULL);
  return fm_drop(prog, serve_after_listen, st);
}

static SzIo *serve_again(void *value, void *env);

static SzIo *serve_loop(ServeSt *st) {
  if (st->left == 0) {
    serve_free(st);
    return pure_drop(NULL);
  }
  return fm_drop(serve_one(st), serve_again, st);
}

static SzIo *serve_again(void *value, void *env) {
  (void)value;
  return serve_loop((ServeSt *)env);
}

typedef struct ServeSpec {
  int64_t port;
  int64_t n;
  int tls;
  int files; /* 1: pack left is pair(pair(env, cert), key) */
  SzCont handler;
} ServeSpec;

static SzIo *serve_after_kick(void *ignored, void *env) {
  SzPair *pack = (SzPair *)env;
  ServeSpec *spec = pack ? (ServeSpec *)pack->right : NULL;
  ServeSt *st = (ServeSt *)sz_rc_alloc(sizeof(ServeSt), SZ_RC_BOX);
  memset(st, 0, sizeof(ServeSt));
  (void)ignored;
  if (!spec)
    sz_panic("sz_net_serve(null spec)");
  st->port = spec->port;
  st->left = spec->n > 0 ? spec->n : -1;
  st->tls = spec->tls;
  st->listen_fd = -1;
  st->listen6_fd = -1;
  st->conn_fd = -1;
  st->handler = spec->handler;
  {
    void *henv = pack->left;
    if (spec->files) {
      SzPair *with_key = (SzPair *)pack->left;
      SzPair *paths = with_key ? (SzPair *)with_key->left : NULL;
      henv = paths ? paths->left : NULL;
      st->cert_path = serve_path_dup(paths ? (SzString *)paths->right : NULL);
      st->key_path = serve_path_dup(with_key ? (SzString *)with_key->right : NULL);
    }
    if (henv)
      sz_retain(henv);
    st->henv = henv;
  }
  {
    SzIo *io = serve_loop(st);
    SzIo *fin = sz_io_delay(serve_cleanup, st);
    SzIo *ens = sz_io_ensure(io, fin);
    sz_release(io);
    sz_release(fin);
    sz_release(st);
    return ens;
  }
}

static SzIo *net_serve_n(int64_t port, int64_t n, int tls, SzCont handler,
                         void *env) {
  ServeSpec *spec;
  SzPair *pack;
  if (!handler)
    sz_panic("sz_net_serve(null handler)");
  spec = (ServeSpec *)sz_rc_alloc(sizeof(ServeSpec), SZ_RC_BOX);
  spec->port = port;
  spec->n = n;
  spec->tls = tls;
  spec->files = 0;
  spec->handler = handler;
  pack = sz_pair_new(env, spec);
  sz_release(spec);
  {
    SzIo *io = fm_drop(sz_io_pure(NULL), serve_after_kick, pack);
    sz_release(pack);
    return io;
  }
}

SzIo *sz_net_serve(int64_t port, SzCont handler, void *env) {
  return net_serve_n(port, 0, 0, handler, env);
}

SzIo *sz_net_serve_once(int64_t port, SzCont handler, void *env) {
  return net_serve_n(port, 1, 0, handler, env);
}

SzIo *sz_net_serve_tls(int64_t port, SzCont handler, void *env) {
  return net_serve_n(port, 0, 1, handler, env);
}

SzIo *sz_net_serve_once_tls(int64_t port, SzCont handler, void *env) {
  return net_serve_n(port, 1, 1, handler, env);
}

static SzIo *net_serve_files(int64_t port, int64_t n, SzString *cert, SzString *key,
                             SzCont handler, void *env) {
  ServeSpec *spec;
  SzPair *paths;
  SzPair *with_key;
  SzPair *pack;
  if (!handler)
    sz_panic("sz_net_serve(null handler)");
  spec = (ServeSpec *)sz_rc_alloc(sizeof(ServeSpec), SZ_RC_BOX);
  spec->port = port;
  spec->n = n;
  spec->tls = 1;
  spec->files = 1;
  spec->handler = handler;
  /* The pair releases the cert and the key if this step does not run. */
  paths = sz_pair_new(env, cert);
  with_key = sz_pair_new(paths, key);
  sz_release(paths);
  pack = sz_pair_new(with_key, spec);
  sz_release(with_key);
  sz_release(spec);
  {
    SzIo *io = fm_drop(sz_io_pure(NULL), serve_after_kick, pack);
    sz_release(pack);
    return io;
  }
}

SzIo *sz_net_serve_tls_files(int64_t port, SzString *cert, SzString *key,
                             SzCont handler, void *env) {
  return net_serve_files(port, 0, cert, key, handler, env);
}

SzIo *sz_net_serve_once_tls_files(int64_t port, SzString *cert, SzString *key,
                                  SzCont handler, void *env) {
  return net_serve_files(port, 1, cert, key, handler, env);
}
