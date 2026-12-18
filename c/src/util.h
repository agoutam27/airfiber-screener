#ifndef SCREENER_UTIL_H
#define SCREENER_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    LOG_ERROR = 0,
    LOG_WARN = 1,
    LOG_INFO = 2,
    LOG_DEBUG = 3,
} log_level_t;

void log_set_level(log_level_t level);
bool log_would_log(log_level_t level); /* lets callers skip building expensive debug output */
void log_enable_ring(bool enable);
void log_msg(log_level_t level, const char *fmt, ...);
size_t log_dump_ring(char *out, size_t cap);

uint64_t now_ms(void);
void sleep_ms(int ms);
bool rand_bytes(uint8_t *buf, size_t len);
uint32_t fast_rand32(void);
void rand_hex(char *out, size_t nbytes);

void str_lcpy(char *dst, const char *src, size_t cap);
char *str_trim(char *s);
const char *str_casestr(const char *haystack, const char *needle);
int str_casecmp(const char *a, const char *b);
int str_ncasecmp(const char *a, const char *b, size_t n);

void md5_hex(const void *data, size_t len, char out[33]);
void sha1_digest(const void *data, size_t len, uint8_t out[20]);
size_t base64_encode(const uint8_t *in, size_t len, char *out, size_t cap);
size_t base64_decode(const char *in, size_t len, uint8_t *out, size_t cap);

/* UTF-8 safe byte clamping */
size_t utf8_clamp_end(const char *s, size_t max_bytes);
const char *utf8_tail_start(const char *s, size_t len, size_t max_bytes);

/* Dynamic growable string buffer */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} strbuf_t;

void strbuf_init(strbuf_t *sb, size_t initial_cap);
void strbuf_free(strbuf_t *sb);
bool strbuf_append(strbuf_t *sb, const char *s, size_t len);
bool strbuf_appendf(strbuf_t *sb, const char *fmt, ...);

#define strbuf_append_lit(sb, lit) strbuf_append((sb), (lit), sizeof(lit) - 1)

/* Bounded byte ring buffer for PCM audio */
typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t head;
    size_t tail;
    size_t len;
} ringbuf_t;

bool ringbuf_init(ringbuf_t *rb, size_t cap);
void ringbuf_free(ringbuf_t *rb);
void ringbuf_clear(ringbuf_t *rb);
size_t ringbuf_write(ringbuf_t *rb, const void *data, size_t len);
size_t ringbuf_read(ringbuf_t *rb, void *out, size_t len);
size_t ringbuf_avail(const ringbuf_t *rb);

#endif
