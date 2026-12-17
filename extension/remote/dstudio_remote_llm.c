#define _POSIX_C_SOURCE 200809L

#include "dstudio_remote_llm.h"
#include "dstudio_wire_string.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <limits.h>
#include <time.h>

/* Private loopback protocol, independently bounded from inference traffic.
 * The host serializes admission and closing: a finishing pull either receives
 * admitted context or seals the turn BEFORE replying. No late message can
 * silently become the next turn. CLI runs without these env vars are unchanged.
 * A missing reply is never retried: delivery may already have happened. */
static char *steer_exchange(unsigned long long turn, unsigned ack, int finishing) {
    const char *port = getenv("DSTUDIO_STEER_PORT"), *key = getenv("DSTUDIO_STEER_KEY");
    if (!port || !key || strlen(key) != 64) return NULL;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return NULL;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int yes = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof yes);
#endif
    struct timeval timeout = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET; addr.sin_port = htons((unsigned short)atoi(port));
    addr.sin_addr.s_addr = htonl(0x7f000001U);
    char body[180], request[512];
    int n = snprintf(body, sizeof body, "%s\n%llu\n%u\n%d", key, turn, ack, finishing);
    int len = snprintf(request, sizeof request,
        "POST /api/agent/steer/pull HTTP/1.1\r\nHost: 127.0.0.1\r\n"
        "X-Requested-With: ds4web\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s", n, body);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr)) { close(fd); return NULL; }
    for (int sent = 0; sent < len;) {
#ifdef MSG_NOSIGNAL
        ssize_t wrote = send(fd, request + sent, (size_t)(len - sent), MSG_NOSIGNAL);
#else
        ssize_t wrote = send(fd, request + sent, (size_t)(len - sent), 0);
#endif
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) { close(fd); return NULL; }
        sent += (int)wrote;
    }
    char response[18432]; size_t used = 0;
    for (;;) {
        ssize_t got = recv(fd, response + used, sizeof response - used - 1, 0);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0 || used == sizeof response - 1) { close(fd); return NULL; }
        if (!got) break;
        used += (size_t)got;
    }
    close(fd); response[used] = 0;
    char *payload = strstr(response, "\r\n\r\n");
    if (strncmp(response, "HTTP/1.1 200 ", 13) || !payload) return NULL;
    /* Exact payload byte count detects truncated successful responses. */
    char *length = strstr(response, "Content-Length:");
    if (!length || strtoul(length + 15, NULL, 10) != used - (size_t)(payload + 4 - response)) return NULL;
    return strdup(payload + 4);
}

dstudio_steer dstudio_steer_begin(void) {
    dstudio_steer s = {0};
    char *reply = steer_exchange(0, 0, 0);
    if (reply) { s.turn = strtoull(reply, NULL, 10); s.enabled = s.turn != 0; free(reply); }
    return s;
}

int dstudio_steer_drain(dstudio_steer *s, int finishing,
                       dstudio_steer_append append, void *owner) {
    int added = 0;
    if (!s->enabled) return 0;
    for (;;) {
        char *reply = steer_exchange(s->turn, s->ack, finishing && !added);
        if (!reply) {
            s->enabled = 0;
            fprintf(stderr, "DStudio: steering delivery unavailable; unconfirmed context is not replayed.\n");
            return added;
        }
        char *text = strchr(reply, '\n');
        unsigned seq = (unsigned)strtoul(reply, NULL, 10);
        if (!seq) { free(reply); return added; }
        if (!text || !text[1] || seq <= s->ack) { free(reply); s->enabled = 0; return added; }
        append(owner, text + 1);
        s->ack = seq; /* ACK only after the owner appended the actual user input. */
        added++;
        free(reply);
    }
}

static void remote_err(char *err, size_t err_len, const char *fmt, ...) {
    if (!err || !err_len) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_len, fmt, ap);
    va_end(ap);
}

void dstudio_remote_buf_free(dstudio_remote_buf *b) {
    if (!b) return;
    free(b->ptr);
    memset(b, 0, sizeof(*b));
}

void dstudio_remote_buf_append(dstudio_remote_buf *b, const char *s, size_t n) {
    if (!b || !s || !n) return;
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 4096;
        while (cap < b->len + n + 1) cap *= 2;
        char *p = (char *)realloc(b->ptr, cap);
        if (!p) return;
        b->ptr = p;
        b->cap = cap;
    }
    memcpy(b->ptr + b->len, s, n);
    b->len += n;
    b->ptr[b->len] = '\0';
}

void dstudio_remote_buf_puts(dstudio_remote_buf *b, const char *s) {
    if (s) dstudio_remote_buf_append(b, s, strlen(s));
}

char *dstudio_remote_buf_take(dstudio_remote_buf *b) {
    if (!b || !b->ptr) return strdup("");
    char *p = b->ptr;
    memset(b, 0, sizeof(*b));
    return p;
}

static void remote_utf8_append(dstudio_remote_buf *b, unsigned cp) {
    char out[4];
    size_t n = 0;
    /* UTF-16 surrogate halves are not Unicode scalar values. Emitting their
     * UTF-8 byte form creates JSON that strict APIs (including DeepSeek)
     * reject as an invalid code point. */
    if ((cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff) cp = 0xfffd;
    if (cp <= 0x7f) {
        out[n++] = (char)cp;
    } else if (cp <= 0x7ff) {
        out[n++] = (char)(0xc0 | (cp >> 6));
        out[n++] = (char)(0x80 | (cp & 0x3f));
    } else if (cp <= 0xffff) {
        out[n++] = (char)(0xe0 | (cp >> 12));
        out[n++] = (char)(0x80 | ((cp >> 6) & 0x3f));
        out[n++] = (char)(0x80 | (cp & 0x3f));
    } else if (cp <= 0x10ffff) {
        out[n++] = (char)(0xf0 | (cp >> 18));
        out[n++] = (char)(0x80 | ((cp >> 12) & 0x3f));
        out[n++] = (char)(0x80 | ((cp >> 6) & 0x3f));
        out[n++] = (char)(0x80 | (cp & 0x3f));
    }
    if (n) dstudio_remote_buf_append(b, out, n);
}

/* Returns the byte length of the valid UTF-8 scalar at s, or zero for an
 * invalid/truncated/overlong sequence. JSON requires Unicode text, but tool
 * output can contain arbitrary bytes, so every remote request must validate
 * content at the final serialization boundary. */
static size_t remote_utf8_scalar_len(const unsigned char *s) {
    unsigned char c = s ? s[0] : 0;
    if (c < 0x80) return c ? 1 : 0;
    if (c >= 0xc2 && c <= 0xdf)
        return s[1] >= 0x80 && s[1] <= 0xbf ? 2 : 0;
    if (c == 0xe0)
        return s[1] >= 0xa0 && s[1] <= 0xbf &&
               s[2] >= 0x80 && s[2] <= 0xbf ? 3 : 0;
    if ((c >= 0xe1 && c <= 0xec) || (c >= 0xee && c <= 0xef))
        return s[1] >= 0x80 && s[1] <= 0xbf &&
               s[2] >= 0x80 && s[2] <= 0xbf ? 3 : 0;
    if (c == 0xed) /* excludes UTF-16 surrogate halves */
        return s[1] >= 0x80 && s[1] <= 0x9f &&
               s[2] >= 0x80 && s[2] <= 0xbf ? 3 : 0;
    if (c == 0xf0)
        return s[1] >= 0x90 && s[1] <= 0xbf &&
               s[2] >= 0x80 && s[2] <= 0xbf &&
               s[3] >= 0x80 && s[3] <= 0xbf ? 4 : 0;
    if (c >= 0xf1 && c <= 0xf3)
        return s[1] >= 0x80 && s[1] <= 0xbf &&
               s[2] >= 0x80 && s[2] <= 0xbf &&
               s[3] >= 0x80 && s[3] <= 0xbf ? 4 : 0;
    if (c == 0xf4)
        return s[1] >= 0x80 && s[1] <= 0x8f &&
               s[2] >= 0x80 && s[2] <= 0xbf &&
               s[3] >= 0x80 && s[3] <= 0xbf ? 4 : 0;
    return 0;
}

void dstudio_remote_json_string(dstudio_remote_buf *b, const char *s) {
    dstudio_remote_buf_puts(b, "\"");
    const unsigned char *p = (const unsigned char *)s;
    while (p && *p) {
        unsigned char c = *p;
        char tmp[8];
        if (c == '"' || c == '\\') {
            tmp[0] = '\\';
            tmp[1] = (char)c;
            dstudio_remote_buf_append(b, tmp, 2);
            p++;
        } else if (c == '\n') {
            dstudio_remote_buf_puts(b, "\\n");
            p++;
        } else if (c == '\r') {
            dstudio_remote_buf_puts(b, "\\r");
            p++;
        } else if (c == '\t') {
            dstudio_remote_buf_puts(b, "\\t");
            p++;
        } else if (c < 0x20) {
            snprintf(tmp, sizeof(tmp), "\\u%04x", c);
            dstudio_remote_buf_puts(b, tmp);
            p++;
        } else if (c < 0x80) {
            dstudio_remote_buf_append(b, (const char *)p, 1);
            p++;
        } else {
            size_t n = remote_utf8_scalar_len(p);
            if (n) {
                dstudio_remote_buf_append(b, (const char *)p, n);
                p += n;
            } else {
                remote_utf8_append(b, 0xfffd);
                p++;
            }
        }
    }
    dstudio_remote_buf_puts(b, "\"");
}

void dstudio_remote_messages_append(dstudio_remote_buf *b,
                                    int *count,
                                    const char *role,
                                    const char *content) {
    if (!b || !count) return;
    if (b->len == 0) dstudio_remote_buf_puts(b, "[");
    if (*count > 0) dstudio_remote_buf_puts(b, ",");
    dstudio_remote_buf_puts(b, "{\"role\":");
    dstudio_remote_json_string(b, role && role[0] ? role : "user");
    dstudio_remote_buf_puts(b, ",\"content\":");
    dstudio_remote_json_string(b, content ? content : "");
    dstudio_remote_buf_puts(b, "}");
    (*count)++;
}

char *dstudio_remote_messages_snapshot(const dstudio_remote_buf *b) {
    dstudio_remote_buf out = {0};
    if (b && b->ptr && b->len) dstudio_remote_buf_append(&out, b->ptr, b->len);
    else dstudio_remote_buf_puts(&out, "[");
    dstudio_remote_buf_puts(&out, "]");
    return dstudio_remote_buf_take(&out);
}

static int write_all_fd(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int read_line_fd(int fd, dstudio_remote_buf *line,
                        dstudio_remote_cancel_cb cancelled, void *ud) {
    line->len = 0;
    if (line->ptr) line->ptr[0] = '\0';
    int idle_ms = 0;
    for (;;) {
        /* Check partial frames too, without adding a callback for every byte.
         * The caller temporarily makes its exclusively-owned stdin nonblocking. */
        if (!(line->len % 4096) && cancelled && cancelled(ud)) return -2;
        char c;
        ssize_t n = read(fd, &c, 1);
        if (n < 0 && errno == EINTR) {
            if (cancelled && cancelled(ud)) return -2;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            /* The runtime's pipe loop runs stdin in non-blocking mode: a gap
             * between streamed model frames is NOT end-of-stream. Wait for
             * more bytes (generous cap: remote models can stall on long
             * prefills) instead of misreading EAGAIN as EOF. */
            struct pollfd p = { .fd = fd, .events = POLLIN };
            if (cancelled && cancelled(ud)) return -2;
            int slice_ms = cancelled ? 100 : 1800000;
            int prc = poll(&p, 1, slice_ms);
            if (prc < 0 && errno == EINTR) continue;
            if (prc < 0) return -1;
            if (!prc) {
                idle_ms += slice_ms;
                if (idle_ms >= 1800000) return line->len ? -1 : 0;
            }
            continue;
        }
        if (n <= 0) return line->len ? -1 : 0;
        idle_ms = 0;
        /* Two JSON envelopes surround an at-most-2-MiB tool batch. The bound
         * includes escaping, and applies independently to ordinary text. */
        if (!c || line->len >= 16u * 1024u * 1024u) return -1;
        size_t before = line->len;
        dstudio_remote_buf_append(line, &c, 1);
        if (line->len != before + 1) return -1;
        if (c == '\n') return 1;
    }
}

static int discard_cancelled_input(int fd) {
    /* The host admits no new prompt before this turn announces WAITING.
     * Drop bytes already queued for the cancelled completion while stdin is
     * still nonblocking; otherwise the outer prompt loop can ingest them.
     * Never wait for the model or an EOF. A continuously flooding peer cannot
     * hold this owner indefinitely. Late host-worker delivery still requires
     * request-generation fencing at the host, not an unbounded drain here. */
    char bytes[4096];
    for (unsigned reads = 0; reads < 4096; reads++) {
        ssize_t n = read(fd, bytes, sizeof bytes);
        if (!n || (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) return 1;
        if (n < 0 && errno != EINTR) return 0;
    }
    return 0;
}

static char *json_string_value(const char *json, const char *key) {
    char pat[96];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != ':') return NULL;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '"') return NULL;
    const char *start = p++;
    while (*p) {
        if (*p == '"') return dstudio_wire_string(start, p + 1);
        if (*p++ == '\\') { if (!*p) return NULL; p++; }
    }
    return NULL;
}

static int json_int_value(const char *json, const char *key, int *out) {
    char pat[96];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != ':') return 0;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p || v < 0 || v > 2147483647L) return 0;
    *out = (int)v;
    return 1;
}

static int rpc_send_request(int id, const char *body, char *err, size_t err_len) {
    dstudio_remote_buf event = {0};
    char num[64];
    dstudio_remote_buf_puts(&event, "\x1e{\"type\":\"model_request\",\"id\":");
    snprintf(num, sizeof num, "%d", id);
    dstudio_remote_buf_puts(&event, num);
    dstudio_remote_buf_puts(&event, ",\"body\":");
    dstudio_remote_json_string(&event, body ? body : "{}");
    dstudio_remote_buf_puts(&event, "}\n");
    int rc = write_all_fd(STDOUT_FILENO, event.ptr ? event.ptr : "", event.len);
    dstudio_remote_buf_free(&event);
    if (rc != 0) {
        remote_err(err, err_len, "failed to send internal model request to DStudio");
        return 1;
    }
    return 0;
}

void dstudio_remote_report_turn_error(const char *error) {
    dstudio_remote_buf event = {0};
    dstudio_remote_buf_puts(&event, "\x1e{\"type\":\"status\",\"state\":\"error\",\"error\":");
    dstudio_remote_json_string(&event, error ? error : "remote model request failed");
    dstudio_remote_buf_puts(&event, "}\n");
    write_all_fd(STDOUT_FILENO, event.ptr ? event.ptr : "", event.len);
    dstudio_remote_buf_free(&event);
    fprintf(stderr, "+DSTUDIO_TURN_ERROR\n"); fflush(stderr);
}


/* ---- Live preview of structured tool calls --------------------------------
 * While the model writes a structured call, the host relays its argument
 * fragments (model_tool_delta). They are scanned here as one JSON object and
 * turned into the live stanza lines a DSML runtime emits while parsing:
 *   tool_call_begin {name}, tool_call_param {param, path}, tool_body_delta {text}
 * (body only for content/text, edit old/new and bash command, in 384-byte or
 * 0.2-second batches). A preview never validates or executes anything: the
 * complete calls still arrive only as model_tool_calls, after the host checked
 * them. A malformed fragment only ends that call's preview.
 * Bounds: 16 calls, 64-byte keys, 1 KiB path, 256 KiB of arguments held while a
 * call's name is still unknown. */
#define PREVIEW_CALLS 16
#define PREVIEW_EARLY_MAX (256u * 1024u)
#define PREVIEW_BATCH 384
#define PREVIEW_SECONDS 0.2

enum { PV_START, PV_KEY_EXPECT, PV_KEY, PV_COLON, PV_VALUE_EXPECT, PV_STRING, PV_OTHER, PV_AFTER, PV_DONE, PV_INVALID };

typedef struct {
    int used, began, state;
    char name[128];
    char key[65]; size_t key_len;
    char param[65], body_param[65];
    int body, is_path;
    char path[1024]; size_t path_len; int path_closed;
    int esc, u_digits; unsigned u_value, hi;
    int depth, other_string, other_esc;
    dstudio_remote_buf batch;
    double last_flush;
    dstudio_remote_buf early;
} preview_call;

typedef struct {
    dstudio_remote_preview_cb emit;
    void *ud;
    preview_call calls[PREVIEW_CALLS];
} preview_state;

static double preview_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void preview_line(preview_state *ps, const char *type, const char *k1, const char *v1,
                         const char *k2, const char *v2) {
    dstudio_remote_buf b = {0};
    dstudio_remote_buf_puts(&b, "\x1e{\"type\":\"");
    dstudio_remote_buf_puts(&b, type);
    dstudio_remote_buf_puts(&b, "\"");
    if (k1) { dstudio_remote_buf_puts(&b, ",\""); dstudio_remote_buf_puts(&b, k1); dstudio_remote_buf_puts(&b, "\":"); dstudio_remote_json_string(&b, v1 ? v1 : ""); }
    if (k2) { dstudio_remote_buf_puts(&b, ",\""); dstudio_remote_buf_puts(&b, k2); dstudio_remote_buf_puts(&b, "\":"); dstudio_remote_json_string(&b, v2 ? v2 : ""); }
    dstudio_remote_buf_puts(&b, "}\n");
    if (b.ptr && ps->emit) ps->emit(ps->ud, b.ptr, b.len);
    dstudio_remote_buf_free(&b);
}

static int preview_body_param(const char *tool, const char *param) {
    if (!strcmp(param, "content") || !strcmp(param, "text")) return 1;
    if (!strcmp(tool, "edit")) return !strcmp(param, "old") || !strcmp(param, "new");
    if (!strcmp(tool, "bash")) return !strcmp(param, "command");
    return 0;
}

/* Largest prefix that does not end inside a UTF-8 sequence. */
static size_t preview_utf8_end(const char *s, size_t len) {
    size_t j = len;
    while (j > 0 && len - j < 3 && ((unsigned char)s[j - 1] & 0xC0) == 0x80) j--;
    if (j == 0) return len;
    unsigned char lead = (unsigned char)s[j - 1];
    if (lead < 0xC0) return len;
    size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
    return (j - 1) + need <= len ? len : j - 1;
}

static void preview_flush(preview_state *ps, preview_call *c, int force) {
    if (!c->batch.len) return;
    double now = preview_now();
    if (!force && c->batch.len < PREVIEW_BATCH && now - c->last_flush < PREVIEW_SECONDS) return;
    size_t end = force ? c->batch.len : preview_utf8_end(c->batch.ptr, c->batch.len);
    if (!end) return;
    char saved = c->batch.ptr[end];
    c->batch.ptr[end] = '\0';
    preview_line(ps, "tool_body_delta", "text", c->batch.ptr, NULL, NULL);
    c->batch.ptr[end] = saved;
    memmove(c->batch.ptr, c->batch.ptr + end, c->batch.len - end + 1);
    c->batch.len -= end;
    c->last_flush = now;
}

/* One decoded byte of the current string value. */
static void preview_put(preview_state *ps, preview_call *c, char ch) {
    if (!ch) return; /* \u0000 cannot travel in a C string; previews skip it */
    if (c->state == PV_KEY) { if (c->key_len < sizeof c->key - 1) c->key[c->key_len++] = ch; return; }
    if (c->is_path) { if (c->path_len < sizeof c->path - 1) c->path[c->path_len++] = ch; return; }
    if (c->body) {
        dstudio_remote_buf_append(&c->batch, &ch, 1);
        if (c->batch.len >= PREVIEW_BATCH * 4) preview_flush(ps, c, 0);
    }
}

static void preview_put_cp(preview_state *ps, preview_call *c, unsigned cp) {
    dstudio_remote_buf tmp = {0};
    remote_utf8_append(&tmp, cp);
    for (size_t i = 0; i < tmp.len; i++) preview_put(ps, c, tmp.ptr[i]);
    dstudio_remote_buf_free(&tmp);
}

static void preview_string_closed(preview_state *ps, preview_call *c) {
    if (c->state == PV_KEY) {
        c->key[c->key_len] = '\0';
        c->state = PV_COLON;
        return;
    }
    if (c->is_path) {
        c->path[c->path_len] = '\0';
        c->path_closed = 1;
        /* A body that opened before its path learns the path now. */
        if (c->body_param[0]) preview_line(ps, "tool_call_param", "param", c->body_param, "path", c->path);
    }
    if (c->body) preview_flush(ps, c, 1);
    c->body = c->is_path = 0;
    c->state = PV_AFTER;
}

/* A string character, in a key or a value; escapes and \u pairs decoded. */
static void preview_string_char(preview_state *ps, preview_call *c, unsigned char ch) {
    if (c->esc == 2) {
        int v = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
        if (v < 0) { c->state = PV_INVALID; return; }
        c->u_value = c->u_value * 16 + (unsigned)v;
        if (++c->u_digits < 4) return;
        c->esc = 0;
        unsigned cp = c->u_value;
        if (cp >= 0xD800 && cp <= 0xDBFF) { if (c->hi) preview_put_cp(ps, c, 0xFFFD); c->hi = cp; return; }
        if (cp >= 0xDC00 && cp <= 0xDFFF && c->hi) { cp = 0x10000 + ((c->hi - 0xD800) << 10) + (cp - 0xDC00); c->hi = 0; }
        else if (c->hi) { preview_put_cp(ps, c, 0xFFFD); c->hi = 0; }
        preview_put_cp(ps, c, cp);
        return;
    }
    if (c->esc == 1) {
        if (ch == 'u') { c->esc = 2; c->u_digits = 0; c->u_value = 0; return; }
        c->esc = 0;
        if (c->hi) { preview_put_cp(ps, c, 0xFFFD); c->hi = 0; }
        char out = ch == 'n' ? '\n' : ch == 't' ? '\t' : ch == 'r' ? '\r' : ch == 'b' ? '\b' : ch == 'f' ? '\f' : (char)ch;
        if (!strchr("\"\\/bfnrt", ch)) { c->state = PV_INVALID; return; }
        preview_put(ps, c, out);
        return;
    }
    if (ch == '\\') { c->esc = 1; return; } /* may start the low half of a pair */
    if (c->hi) { preview_put_cp(ps, c, 0xFFFD); c->hi = 0; }
    if (ch == '"') { preview_string_closed(ps, c); return; }
    preview_put(ps, c, (char)ch);
}

static void preview_value_opened(preview_state *ps, preview_call *c, int string) {
    snprintf(c->param, sizeof c->param, "%s", c->key);
    preview_line(ps, "tool_call_param", "param", c->param, "path", c->path_closed ? c->path : "");
    c->is_path = string && !strcmp(c->param, "path");
    c->body = string && !c->is_path && preview_body_param(c->name, c->param);
    if (c->body) snprintf(c->body_param, sizeof c->body_param, "%s", c->param);
    c->last_flush = preview_now();
    if (c->is_path) c->path_len = 0;
}

static void preview_scan(preview_state *ps, preview_call *c, const char *s, size_t n) {
    for (size_t i = 0; i < n && c->state != PV_INVALID && c->state != PV_DONE; i++) {
        unsigned char ch = (unsigned char)s[i];
        int ws = ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
        switch (c->state) {
        case PV_START: if (ch == '{') c->state = PV_KEY_EXPECT; else if (!ws) c->state = PV_INVALID; break;
        case PV_KEY_EXPECT:
            if (ch == '"') { c->state = PV_KEY; c->key_len = 0; c->esc = 0; c->hi = 0; }
            else if (ch == '}') c->state = PV_DONE;
            else if (!ws) c->state = PV_INVALID;
            break;
        case PV_KEY: case PV_STRING: preview_string_char(ps, c, ch); break;
        case PV_COLON: if (ch == ':') c->state = PV_VALUE_EXPECT; else if (!ws) c->state = PV_INVALID; break;
        case PV_VALUE_EXPECT:
            if (ws) break;
            if (ch == '"') { c->state = PV_STRING; c->esc = 0; c->hi = 0; preview_value_opened(ps, c, 1); break; }
            preview_value_opened(ps, c, 0);
            c->state = PV_OTHER; c->depth = 0; c->other_string = c->other_esc = 0;
            i--; /* rescan this byte as the value's first byte */
            break;
        case PV_OTHER:
            if (c->other_string) {
                if (c->other_esc) c->other_esc = 0;
                else if (ch == '\\') c->other_esc = 1;
                else if (ch == '"') c->other_string = 0;
            } else if (ch == '"') c->other_string = 1;
            else if (ch == '{' || ch == '[') c->depth++;
            else if ((ch == '}' || ch == ']') && c->depth > 0) c->depth--;
            else if (c->depth == 0 && ch == ',') c->state = PV_KEY_EXPECT;
            else if (c->depth == 0 && ch == '}') c->state = PV_DONE;
            break;
        case PV_AFTER:
            if (ch == ',') c->state = PV_KEY_EXPECT;
            else if (ch == '}') c->state = PV_DONE;
            else if (!ws) c->state = PV_INVALID;
            break;
        default: break;
        }
    }
    if (c->state == PV_STRING && c->body) preview_flush(ps, c, 0);
}

/* One model_tool_delta: the call's name (when first known) and/or a fragment
 * of its JSON arguments. */
static void preview_feed(preview_state *ps, int index, const char *name, const char *fragment) {
    if (!ps || !ps->emit || index < 0 || index >= PREVIEW_CALLS) return;
    preview_call *c = &ps->calls[index];
    c->used = 1;
    if (name && name[0] && !c->began) {
        snprintf(c->name, sizeof c->name, "%s", name);
        c->began = 1;
        preview_line(ps, "tool_call_begin", "name", c->name, NULL, NULL);
        if (c->early.len) { preview_scan(ps, c, c->early.ptr, c->early.len); dstudio_remote_buf_free(&c->early); }
    }
    if (!fragment || !fragment[0]) return;
    size_t n = strlen(fragment);
    if (!c->began) {
        if (c->early.len + n <= PREVIEW_EARLY_MAX) dstudio_remote_buf_append(&c->early, fragment, n);
        else c->state = PV_INVALID;
        return;
    }
    preview_scan(ps, c, fragment, n);
}

static void preview_free(preview_state *ps) {
    if (!ps) return;
    for (int i = 0; i < PREVIEW_CALLS; i++) {
        dstudio_remote_buf_free(&ps->calls[i].batch);
        dstudio_remote_buf_free(&ps->calls[i].early);
    }
}

/* Retry only pre-response LAN connection/upload failures, with the identical
 * immutable request. A model has no tool effects: tools are dispatched by its
 * owner only after a validated response. Never replay received text/previews or
 * an executable candidate. The host fences/reaps the old request before the
 * next ID is admitted. Three bounded delays, no inference/read deadline. */
static int remote_lan_setup_error(const char *message) {
    const char *prefixes[] = {"failed to send LAN model request", "could not connect to LAN model host",
                              "could not resolve LAN model host"};
    for (size_t i = 0; message && i < sizeof prefixes / sizeof *prefixes; i++) {
        size_t n = strlen(prefixes[i]);
        if (!strncmp(message, prefixes[i], n) && (!message[n] || message[n] == ' ')) return 1;
    }
    return 0;
}

static int remote_retry_wait(int attempt, dstudio_remote_buf *line,
                              dstudio_remote_cancel_cb cancelled, void *ud) {
    int remaining = 250 << (attempt - 1), frames = 0;
    while (remaining > 0) {
        if (cancelled && cancelled(ud)) return 2;
        int slice = remaining < 50 ? remaining : 50;
        struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};
        int ready = poll(&input, 1, slice);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || (input.revents & (POLLHUP | POLLERR | POLLNVAL))) return 1;
        remaining -= slice;
        if (!ready) continue;
        int status = read_line_fd(STDIN_FILENO, line, cancelled, ud);
        if (status == -2) return 2;
        if (status <= 0 || ++frames > 32) return 1;
        if (strstr(line->ptr, "\"type\":\"control\"") && strstr(line->ptr, "\"name\":\"interrupt\"")) return 2;
        /* Only superseded model frames can be discarded on this private pipe. */
        if (!strstr(line->ptr, "\"type\":\"model_")) return 1;
    }
    return cancelled && cancelled(ud) ? 2 : 0;
}

static int remote_chat_stream(const char *base_url,
                               const char *model,
                               const char *messages_json,
                               int think_level,
                               float temperature,
                               float top_p,
                               float min_p,
                               int max_tokens,
                               dstudio_remote_chunk_cb cb,
                               void *ud,
                               dstudio_remote_cancel_cb cancelled,
                               char *err,
                               size_t err_len,
                               const char *tools_json,
                               char **tool_calls_json,
                               dstudio_remote_preview_cb preview,
                               void *preview_ud) {
    if (tool_calls_json) *tool_calls_json = NULL;
    if (cancelled && cancelled(ud)) return 2;
    if (!base_url || !base_url[0]) {
        remote_err(err, err_len, "remote model host is missing");
        return 1;
    }
    if (strncmp(base_url, "http://", 7) != 0 && strncmp(base_url, "https://", 8) != 0) {
        remote_err(err, err_len, "remote model host must be http:// (LAN) or https:// (cloud API)");
        return 1;
    }

    /* Cloud endpoints (https) speak plain OpenAI-compatible JSON: the ds4-only
     * knobs (think, reasoning_effort, min_p) get requests rejected outright.
     * A non-positive max_tokens is the quality-first "until EOS" sentinel and
     * is omitted, allowing the provider/model to use its native boundary. */
    int cloud = strncmp(base_url, "https://", 8) == 0;
    dstudio_remote_buf body = {0};
    dstudio_remote_buf_puts(&body, "{\"model\":");
    dstudio_remote_json_string(&body, model && model[0] ? model : "ds4");
    dstudio_remote_buf_puts(&body, ",\"stream\":true,\"messages\":");
    dstudio_remote_buf_puts(&body, messages_json && messages_json[0] ? messages_json : "[]");
    if (tools_json) {
        dstudio_remote_buf_puts(&body, ",\"tools\":");
        dstudio_remote_buf_puts(&body, tools_json);
    }
    if (!cloud) {
        dstudio_remote_buf_puts(&body, ",\"think\":");
        dstudio_remote_buf_puts(&body, think_level > 0 ? "true" : "false");
        if (think_level > 0) {
            dstudio_remote_buf_puts(&body, ",\"reasoning_effort\":");
            dstudio_remote_json_string(&body, think_level >= 2 ? "max" : "high");
        }
        /* Template-driven servers (llama.cpp, ds4-server) switch thinking
         * through the chat template; both read this standard field. */
        dstudio_remote_buf_puts(&body, ",\"chat_template_kwargs\":{\"enable_thinking\":");
        dstudio_remote_buf_puts(&body, think_level > 0 ? "true}" : "false}");
    }
    char num[160];
    if (cloud) {
        snprintf(num, sizeof(num), ",\"temperature\":%.4g,\"top_p\":%.4g",
                 (double)temperature, (double)top_p);
    } else {
        snprintf(num, sizeof(num), ",\"temperature\":%.4g,\"top_p\":%.4g,\"min_p\":%.4g",
                 (double)temperature, (double)top_p, (double)min_p);
    }
    dstudio_remote_buf_puts(&body, num);
    /* The admitted model owns its output budget. A non-positive runtime
     * sentinel omits max_tokens entirely (until EOS); a positive caller request
     * is forwarded unchanged so no transport-side cap can truncate a long
     * structured tool call or report. */
    int mt = max_tokens;
    if (mt == INT32_MAX) mt = 0; /* runtime uncapped sentinel: omit max_tokens */
    if (mt > 0) {
        snprintf(num, sizeof(num), ",\"max_tokens\":%d", mt);
        dstudio_remote_buf_puts(&body, num);
    }
    dstudio_remote_buf_puts(&body, "}");

    static int next_id = 1;
    int id = next_id;
    next_id = next_id == INT_MAX ? 1 : next_id + 1;
    if (rpc_send_request(id, body.ptr ? body.ptr : "{}", err, err_len) != 0) {
        dstudio_remote_buf_free(&body);
        return 1;
    }
    /* A signal may arrive between checking its latch and blocking in read.
     * A short poll on nonblocking stdin closes that lost-wakeup window, even
     * with SA_RESTART. Restore the original flags on every terminal path. */
    int old_flags = fcntl(STDIN_FILENO, F_GETFL);
    if (old_flags < 0 || (!(old_flags & O_NONBLOCK) &&
                         fcntl(STDIN_FILENO, F_SETFL, old_flags | O_NONBLOCK) < 0)) {
        remote_err(err, err_len, "could not prepare interruptible model input");
        dstudio_remote_buf_free(&body);
        return 1;
    }
    dstudio_remote_buf line = {0};
    char *candidate_calls = NULL;
    preview_state live = { .emit = tool_calls_json ? preview : NULL, .ud = preview_ud };
    int read_status, result = 1, retries = 0, received = 0;
    while ((read_status = read_line_fd(STDIN_FILENO, &line, cancelled, ud)) > 0) {
        if (cancelled && cancelled(ud)) { result = 2; goto finished; }
        const char *p = line.ptr ? line.ptr : "";
        if ((unsigned char)p[0] != 0x1e) continue;
        p++;
        /* DS4UI: the launcher can interrupt the current turn by writing this
         * control frame; it must be honored even while a model stream is open
         * (the frame shares the same stdin as the model deltas). */
        if (strstr(p, "\"type\":\"control\"") &&
            strstr(p, "\"name\":\"interrupt\"")) {
            result = 2;
            goto finished;
        }
        if (!strstr(p, "\"type\":\"model_")) continue;
        int got_id = -1;
        if (!json_int_value(p, "id", &got_id) || got_id != id) continue;

        char *type = json_string_value(p, "type");
        if (type && !strcmp(type, "model_delta")) {
            received = 1;
            char *kind = json_string_value(p, "kind");
            char *text = json_string_value(p, "text");
            int valid = !candidate_calls && kind && text &&
                (!strcmp(kind, "reasoning") || !strcmp(kind, "content"));
            if (valid && text[0] && cb) cb(ud, kind, text, strlen(text));
            free(kind);
            free(text);
            if (!valid) {
                free(type);
                remote_err(err, err_len, "invalid internal model delta");
                goto failed;
            }
        } else if (type && !strcmp(type, "model_tool_delta")) {
            received = 1;
            /* Preview only; older runtimes ignore this frame entirely. */
            int index = -1;
            if (live.emit && !candidate_calls && json_int_value(p, "index", &index)) {
                char *name = json_string_value(p, "name");
                char *text = json_string_value(p, "text");
                preview_feed(&live, index, name, text);
                free(name);
                free(text);
            }
        } else if (type && !strcmp(type, "model_tool_calls")) {
            if (!tool_calls_json || candidate_calls ||
                !(candidate_calls = json_string_value(p, "text")) || candidate_calls[0] != '[') {
                free(type);
                remote_err(err, err_len, "unexpected or duplicate structured model tools");
                goto failed;
            }
        } else if (type && !strcmp(type, "model_done")) {
            if (tool_calls_json) {
                char *finish = json_string_value(p, "text");
                int valid = finish && !strcmp(finish, candidate_calls ? "tool_calls" : "stop");
                free(finish);
                if (!valid) {
                    free(type);
                    remote_err(err, err_len, "structured model completion is incomplete");
                    goto failed;
                }
                *tool_calls_json = candidate_calls;
                candidate_calls = NULL;
            }
            free(type);
            result = 0;
            goto finished;
        } else if (type && !strcmp(type, "model_error")) {
            char *msg = json_string_value(p, "error");
            int retry = !cloud && !received && !candidate_calls && retries < 3 && remote_lan_setup_error(msg);
            remote_err(err, err_len, "%s", msg && msg[0] ? msg : "remote model request failed");
            free(msg);
            free(type);
            if (retry) {
                retries++;
                char notice[256];
                int n = snprintf(notice, sizeof notice,
                    "\x1e{\"type\":\"runtime_notice\",\"text\":\"LAN connection interrupted. Retrying the same model request (%d/3).\"}\n", retries);
                if (write_all_fd(STDOUT_FILENO, notice, (size_t)n)) goto failed;
                int wait = remote_retry_wait(retries, &line, cancelled, ud);
                if (wait == 2) { result = 2; goto finished; }
                if (wait) goto failed;
                id = next_id; next_id = next_id == INT_MAX ? 1 : next_id + 1;
                if (rpc_send_request(id, body.ptr, err, err_len)) goto failed;
                continue;
            }
            goto failed;
        }
        free(type);
    }

    if (read_status == -2) { result = 2; goto finished; }
    remote_err(err, err_len, read_status < 0 ? "invalid, truncated or oversized internal model frame" :
               "internal model stream ended before completion");
failed:
    result = 1;
finished:
    dstudio_remote_buf_free(&body);
    free(candidate_calls);
    preview_free(&live);
    dstudio_remote_buf_free(&line);
    if (result == 2 && !discard_cancelled_input(STDIN_FILENO)) {
        remote_err(err, err_len, "cancelled model input did not drain within its bound");
        result = 1;
    }
    if (!(old_flags & O_NONBLOCK) && fcntl(STDIN_FILENO, F_SETFL, old_flags) < 0) {
        if (tool_calls_json) { free(*tool_calls_json); *tool_calls_json = NULL; }
        remote_err(err, err_len, "could not restore model input flags");
        return 1;
    }
    if (result == 0 && err && err_len) err[0] = 0;
    return result;
}

int dstudio_remote_chat_stream(const char *base_url, const char *model,
                               const char *messages_json, int think_level,
                               float temperature, float top_p, float min_p,
                               int max_tokens, dstudio_remote_chunk_cb cb, void *ud,
                               dstudio_remote_cancel_cb cancelled,
                               char *err, size_t err_len) {
    return remote_chat_stream(base_url, model, messages_json, think_level, temperature,
        top_p, min_p, max_tokens, cb, ud, cancelled, err, err_len, NULL, NULL, NULL, NULL);
}

int dstudio_remote_chat_stream_tools_preview(const char *base_url, const char *model,
                                             const char *messages_json, const char *tools_json,
                                             int think_level, float temperature, float top_p, float min_p,
                                             int max_tokens, dstudio_remote_chunk_cb cb, void *ud,
                                             dstudio_remote_cancel_cb cancelled,
                                             dstudio_remote_preview_cb preview, void *preview_ud,
                                             char **tool_calls_json, char *err, size_t err_len) {
    if (!tool_calls_json || !tools_json || tools_json[0] != '[' || strlen(tools_json) > 1024u * 1024u) {
        if (tool_calls_json) *tool_calls_json = NULL;
        remote_err(err, err_len, "structured model request requires bounded tool schemas and a result owner");
        return 1;
    }
    return remote_chat_stream(base_url, model, messages_json, think_level, temperature,
        top_p, min_p, max_tokens, cb, ud, cancelled, err, err_len, tools_json, tool_calls_json, preview, preview_ud);
}

int dstudio_remote_chat_stream_tools(const char *base_url, const char *model,
                                     const char *messages_json, const char *tools_json,
                                     int think_level, float temperature, float top_p, float min_p,
                                     int max_tokens, dstudio_remote_chunk_cb cb, void *ud,
                                     dstudio_remote_cancel_cb cancelled,
                                     char **tool_calls_json, char *err, size_t err_len) {
    return dstudio_remote_chat_stream_tools_preview(base_url, model, messages_json, tools_json, think_level,
        temperature, top_p, min_p, max_tokens, cb, ud, cancelled, NULL, NULL, tool_calls_json, err, err_len);
}
