#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOG_RING_SIZE (32 * 1024)

static log_level_t g_log_level = LOG_INFO;
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static char *g_log_ring = NULL;
static size_t g_log_pos = 0;
static bool g_log_wrapped = false;

void log_set_level(log_level_t level) {
    g_log_level = level;
}

bool log_would_log(log_level_t level) {
    return level <= g_log_level;
}

void log_enable_ring(bool enable) {
    pthread_mutex_lock(&g_log_mu);
    if (enable && !g_log_ring) {
        g_log_ring = calloc(1, LOG_RING_SIZE);
        g_log_pos = 0;
        g_log_wrapped = false;
    } else if (!enable && g_log_ring) {
        free(g_log_ring);
        g_log_ring = NULL;
        g_log_pos = 0;
        g_log_wrapped = false;
    }
    pthread_mutex_unlock(&g_log_mu);
}

static void log_ring_append(const char *s, size_t len) {
    if (!g_log_ring) return;
    for (size_t i = 0; i < len; i++) {
        g_log_ring[g_log_pos++] = s[i];
        if (g_log_pos >= LOG_RING_SIZE) {
            g_log_pos = 0;
            g_log_wrapped = true;
        }
    }
}

void log_msg(log_level_t level, const char *fmt, ...) {
    if (level > g_log_level) return;
    static const char *names[] = {"ERR", "WRN", "INF", "DBG"};

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);

    char line[1024];
    int prefix = snprintf(line, sizeof(line), "%02d:%02d:%02d.%03ld %s ",
                          tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000L,
                          names[level]);
    if (prefix < 0) return;

    va_list ap;
    va_start(ap, fmt);
    int body = vsnprintf(line + prefix, sizeof(line) - (size_t)prefix - 2, fmt, ap);
    va_end(ap);
    if (body < 0) return;

    size_t total = (size_t)prefix + (size_t)body;
    if (total > sizeof(line) - 2) total = sizeof(line) - 2;
    line[total++] = '\n';
    line[total] = '\0';

    pthread_mutex_lock(&g_log_mu);
    fwrite(line, 1, total, stderr);
    log_ring_append(line, total);
    pthread_mutex_unlock(&g_log_mu);
}

size_t log_dump_ring(char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    pthread_mutex_lock(&g_log_mu);
    if (!g_log_ring) {
        out[0] = '\0';
        pthread_mutex_unlock(&g_log_mu);
        return 0;
    }
    size_t n = 0;
    if (!g_log_wrapped) {
        n = g_log_pos < cap - 1 ? g_log_pos : cap - 1;
        memcpy(out, g_log_ring, n);
    } else {
        size_t first = LOG_RING_SIZE - g_log_pos;
        if (first + g_log_pos <= cap - 1) {
            memcpy(out, g_log_ring + g_log_pos, first);
            memcpy(out + first, g_log_ring, g_log_pos);
            n = first + g_log_pos;
        } else {
            size_t take = cap - 1;
            if (take <= g_log_pos) {
                memcpy(out, g_log_ring + g_log_pos - take, take);
            } else {
                size_t head_part = take - g_log_pos;
                memcpy(out, g_log_ring + LOG_RING_SIZE - head_part, head_part);
                memcpy(out + head_part, g_log_ring, g_log_pos);
            }
            n = take;
        }
    }
    out[n] = '\0';
    pthread_mutex_unlock(&g_log_mu);
    return n;
}

uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

void sleep_ms(int ms) {
    if (ms <= 0) return;
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

bool rand_bytes(uint8_t *buf, size_t len) {
    if (!buf || len == 0) return true;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return false;
    size_t got = 0;
    while (got < len) {
        ssize_t r = read(fd, buf + got, len - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return false;
        }
        if (r == 0) {
            close(fd);
            return false;
        }
        got += (size_t)r;
    }
    close(fd);
    return true;
}

uint32_t fast_rand32(void) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static uint32_t state = 0;
    pthread_mutex_lock(&mu);
    if (state == 0) {
        uint32_t seed = 0;
        if (!rand_bytes((uint8_t *)&seed, sizeof(seed)) || seed == 0) {
            seed = (uint32_t)now_ms() ^ (uint32_t)getpid() ^ 0x9e3779b9U;
            if (seed == 0) seed = 0x12345678U;
        }
        state = seed;
    }
    uint32_t x = state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    state = x;
    pthread_mutex_unlock(&mu);
    return x;
}

void rand_hex(char *out, size_t nbytes) {
    static const char hex[] = "0123456789abcdef";
    uint8_t tmp[64];
    if (nbytes > sizeof(tmp)) nbytes = sizeof(tmp);
    for (size_t i = 0; i < nbytes; ) {
        uint32_t r = fast_rand32();
        for (int b = 0; b < 4 && i < nbytes; b++, i++) {
            tmp[i] = (uint8_t)((r >> (b * 8)) & 0xFF);
        }
    }
    for (size_t i = 0; i < nbytes; i++) {
        out[i * 2] = hex[(tmp[i] >> 4) & 0xF];
        out[i * 2 + 1] = hex[tmp[i] & 0xF];
    }
    out[nbytes * 2] = '\0';
}

void str_lcpy(char *dst, const char *src, size_t cap) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t len = strlen(src);
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

char *str_trim(char *s) {
    if (!s) return s;
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
    return s;
}

int str_casecmp(const char *a, const char *b) {
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++; b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

int str_ncasecmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int ca = tolower((unsigned char)a[i]);
        int cb = tolower((unsigned char)b[i]);
        if (ca != cb || ca == 0) return ca - cb;
    }
    return 0;
}

const char *str_casestr(const char *haystack, const char *needle) {
    if (!haystack || !needle || !*needle) return haystack;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        if (str_ncasecmp(p, needle, nlen) == 0) return p;
    }
    return NULL;
}

/* --- RFC 1321 MD5 --- */
typedef struct {
    uint32_t state[4];
    uint64_t count;
    uint8_t buf[64];
} md5_ctx_t;

static inline uint32_t rotl32(uint32_t x, uint32_t n) {
    return (x << n) | (x >> (32 - n));
}

static void md5_transform(uint32_t state[4], const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
        0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
        0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
        0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
        0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
        0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
        0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
        0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391
    };
    static const uint8_t s[64] = {
        7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
        5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
        4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
        6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
    };
    uint32_t m[16];
    for (int i = 0; i < 16; i++) {
        m[i] = (uint32_t)block[i * 4] | ((uint32_t)block[i * 4 + 1] << 8) |
               ((uint32_t)block[i * 4 + 2] << 16) | ((uint32_t)block[i * 4 + 3] << 24);
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f, g;
        if (i < 16)      { f = (b & c) | ((~b) & d); g = (uint32_t)i; }
        else if (i < 32) { f = (d & b) | ((~d) & c); g = (uint32_t)((5 * i + 1) % 16); }
        else if (i < 48) { f = b ^ c ^ d;            g = (uint32_t)((3 * i + 5) % 16); }
        else             { f = c ^ (b | (~d));       g = (uint32_t)((7 * i) % 16); }
        uint32_t tmp = d;
        d = c;
        c = b;
        b = b + rotl32(a + f + k[i] + m[g], s[i]);
        a = tmp;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
}

static void md5_update(md5_ctx_t *ctx, const void *in, size_t len) {
    const uint8_t *p = (const uint8_t *)in;
    size_t idx = (size_t)(ctx->count & 63);
    ctx->count += len;
    if (idx > 0 && idx + len >= 64) {
        memcpy(ctx->buf + idx, p, 64 - idx);
        md5_transform(ctx->state, ctx->buf);
        p += 64 - idx;
        len -= 64 - idx;
        idx = 0;
    }
    while (len >= 64) {
        md5_transform(ctx->state, p);
        p += 64;
        len -= 64;
    }
    if (len > 0) memcpy(ctx->buf + idx, p, len);
}

void md5_hex(const void *data, size_t len, char out[33]) {
    md5_ctx_t ctx = {{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476}, 0, {0}};
    md5_update(&ctx, data, len);
    uint64_t bits = ctx.count * 8;
    uint8_t pad[64] = {0x80};
    size_t idx = (size_t)(ctx.count & 63);
    size_t pad_len = (idx < 56) ? (56 - idx) : (120 - idx);
    md5_update(&ctx, pad, pad_len);
    uint8_t len_le[8];
    for (int i = 0; i < 8; i++) len_le[i] = (uint8_t)((bits >> (i * 8)) & 0xFF);
    md5_update(&ctx, len_le, 8);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
            uint8_t byte = (uint8_t)((ctx.state[i] >> (j * 8)) & 0xFF);
            out[(i * 4 + j) * 2] = hex[(byte >> 4) & 0xF];
            out[(i * 4 + j) * 2 + 1] = hex[byte & 0xF];
        }
    }
    out[32] = '\0';
}

/* --- RFC 3174 SHA-1 (for WebSocket Sec-WebSocket-Accept) --- */
typedef struct {
    uint32_t h[5];
    uint64_t bits;
    uint8_t buf[64];
    size_t idx;
} sha1_ctx_t;

static void sha1_block(uint32_t h[5], const uint8_t b[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16) |
               ((uint32_t)b[i * 4 + 2] << 8) | (uint32_t)b[i * 4 + 3];
    }
    for (int i = 16; i < 80; i++) {
        w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    uint32_t a = h[0], b1 = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b1 & c) | ((~b1) & d);           k = 0x5A827999U; }
        else if (i < 40) { f = b1 ^ c ^ d;                       k = 0x6ED9EBA1U; }
        else if (i < 60) { f = (b1 & c) | (b1 & d) | (c & d);    k = 0x8F1BBCDCU; }
        else             { f = b1 ^ c ^ d;                       k = 0xCA62C1D6U; }
        uint32_t tmp = rotl32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rotl32(b1, 30); b1 = a; a = tmp;
    }
    h[0] += a; h[1] += b1; h[2] += c; h[3] += d; h[4] += e;
}

void sha1_digest(const void *data, size_t len, uint8_t out[20]) {
    sha1_ctx_t ctx = {{0x67452301U, 0xEFCDAB89U, 0x98BADCFEU, 0x10325476U, 0xC3D2E1F0U}, 0, {0}, 0};
    const uint8_t *p = (const uint8_t *)data;
    ctx.bits = (uint64_t)len * 8ULL;
    for (size_t i = 0; i < len; i++) {
        ctx.buf[ctx.idx++] = p[i];
        if (ctx.idx == 64) { sha1_block(ctx.h, ctx.buf); ctx.idx = 0; }
    }
    ctx.buf[ctx.idx++] = 0x80;
    if (ctx.idx > 56) {
        while (ctx.idx < 64) ctx.buf[ctx.idx++] = 0;
        sha1_block(ctx.h, ctx.buf);
        ctx.idx = 0;
    }
    while (ctx.idx < 56) ctx.buf[ctx.idx++] = 0;
    for (int i = 0; i < 8; i++) ctx.buf[56 + i] = (uint8_t)((ctx.bits >> ((7 - i) * 8)) & 0xFF);
    sha1_block(ctx.h, ctx.buf);
    for (int i = 0; i < 5; i++) {
        out[i * 4 + 0] = (uint8_t)(ctx.h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(ctx.h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(ctx.h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)ctx.h[i];
    }
}

/* --- Base64 --- */
size_t base64_encode(const uint8_t *in, size_t len, char *out, size_t cap) {
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t need = ((len + 2) / 3) * 4;
    if (!out || cap <= need) return 0;
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = ((uint32_t)in[i]) << 16;
        if (i + 1 < len) v |= ((uint32_t)in[i + 1]) << 8;
        if (i + 2 < len) v |= (uint32_t)in[i + 2];
        out[o++] = b64[(v >> 18) & 0x3F];
        out[o++] = b64[(v >> 12) & 0x3F];
        out[o++] = (i + 1 < len) ? b64[(v >> 6) & 0x3F] : '=';
        out[o++] = (i + 2 < len) ? b64[v & 0x3F] : '=';
    }
    out[o] = '\0';
    return o;
}

static const int8_t B64_LUT[256] = {
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
    52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
    -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
    15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
    -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
    41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
};

size_t base64_decode(const char *in, size_t len, uint8_t *out, size_t cap) {
    size_t o = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < len; i++) {
        int8_t v = B64_LUT[(unsigned char)in[i]];
        if (v < 0) continue;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o < cap) out[o++] = (uint8_t)((acc >> bits) & 0xFF);
        }
    }
    return o;
}

/* --- UTF-8 safe slicing --- */
size_t utf8_clamp_end(const char *s, size_t max_bytes) {
    if (!s) return 0;
    size_t len = strlen(s);
    if (len <= max_bytes) return len;
    size_t n = max_bytes;
    /* Back up past any UTF-8 continuation bytes */
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    return n;
}

const char *utf8_tail_start(const char *s, size_t len, size_t max_bytes) {
    if (!s || len <= max_bytes) return s ? s : "";
    size_t start = len - max_bytes;
    while (start < len && ((unsigned char)s[start] & 0xC0) == 0x80) start++;
    return s + start;
}

/* --- strbuf --- */
void strbuf_init(strbuf_t *sb, size_t initial_cap) {
    sb->cap = initial_cap > 0 ? initial_cap : 256;
    sb->len = 0;
    sb->data = malloc(sb->cap);
    if (sb->data) sb->data[0] = '\0';
    else sb->cap = 0;
}

void strbuf_free(strbuf_t *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = sb->cap = 0;
}

static bool strbuf_grow(strbuf_t *sb, size_t extra) {
    if (extra > SIZE_MAX - 1 || sb->len > SIZE_MAX - 1 - extra) return false;
    size_t need = sb->len + extra + 1;
    if (need <= sb->cap) return true;
    size_t ncap = sb->cap ? sb->cap : 256;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) { ncap = need; break; }
        ncap *= 2;
    }
    char *nd = realloc(sb->data, ncap);
    if (!nd) return false;
    sb->data = nd;
    sb->cap = ncap;
    return true;
}

bool strbuf_append(strbuf_t *sb, const char *s, size_t len) {
    if (len == 0) return true;
    if (!s || !strbuf_grow(sb, len)) return false;
    memcpy(sb->data + sb->len, s, len);
    sb->len += len;
    sb->data[sb->len] = '\0';
    return true;
}

bool strbuf_appendf(strbuf_t *sb, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) { va_end(ap2); return false; }
    if (!strbuf_grow(sb, (size_t)need)) { va_end(ap2); return false; }
    vsnprintf(sb->data + sb->len, sb->cap - sb->len, fmt, ap2);
    va_end(ap2);
    sb->len += (size_t)need;
    return true;
}

/* --- ringbuf --- */
bool ringbuf_init(ringbuf_t *rb, size_t cap) {
    rb->buf = malloc(cap);
    if (!rb->buf) return false;
    rb->cap = cap;
    rb->head = rb->tail = rb->len = 0;
    return true;
}

void ringbuf_free(ringbuf_t *rb) {
    free(rb->buf);
    rb->buf = NULL;
    rb->cap = rb->head = rb->tail = rb->len = 0;
}

void ringbuf_clear(ringbuf_t *rb) {
    rb->head = rb->tail = rb->len = 0;
}

size_t ringbuf_avail(const ringbuf_t *rb) {
    return rb->len;
}

size_t ringbuf_write(ringbuf_t *rb, const void *data, size_t len) {
    if (!rb->buf || len == 0) return 0;
    const uint8_t *src = (const uint8_t *)data;
    if (len > rb->cap) {
        src += len - rb->cap;
        len = rb->cap;
    }
    if (rb->len + len > rb->cap) {
        size_t drop = (rb->len + len) - rb->cap;
        rb->head = (rb->head + drop) % rb->cap;
        rb->len -= drop;
    }
    size_t first = rb->cap - rb->tail;
    if (first > len) first = len;
    memcpy(rb->buf + rb->tail, src, first);
    if (len > first) memcpy(rb->buf, src + first, len - first);
    rb->tail = (rb->tail + len) % rb->cap;
    rb->len += len;
    return len;
}

size_t ringbuf_read(ringbuf_t *rb, void *out, size_t len) {
    if (!rb->buf || len == 0 || rb->len == 0) return 0;
    if (len > rb->len) len = rb->len;
    uint8_t *dst = (uint8_t *)out;
    size_t first = rb->cap - rb->head;
    if (first > len) first = len;
    memcpy(dst, rb->buf + rb->head, first);
    if (len > first) memcpy(dst + first, rb->buf, len - first);
    rb->head = (rb->head + len) % rb->cap;
    rb->len -= len;
    return len;
}
