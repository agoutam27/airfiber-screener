#ifndef SCREENER_JSON_H
#define SCREENER_JSON_H

#include "util.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    JSON_NULL = 0,
    JSON_BOOL,
    JSON_NUMBER,
    JSON_STRING,
    JSON_ARRAY,
    JSON_OBJECT,
} json_type_t;

typedef struct jval jval_t;

struct jval {
    json_type_t type;
    bool is_int;
    union {
        bool b;
        double num;
        int64_t i;
        char *str;
        struct {
            jval_t **items;
            size_t count;
        } arr;
        struct {
            char **keys;
            jval_t **vals;
            size_t count;
        } obj;
    } u;
};

jval_t *json_parse(const char *text, size_t len);
void json_free(jval_t *v);

const jval_t *json_get(const jval_t *obj, const char *key);
const char *json_get_str(const jval_t *obj, const char *key);
double json_get_num(const jval_t *obj, const char *key, double def);
int64_t json_get_int64(const jval_t *obj, const char *key, int64_t def);
bool json_get_bool(const jval_t *obj, const char *key, bool def);
const jval_t *json_at(const jval_t *arr, size_t idx);

/* JSON writer helpers built on strbuf_t */
void jbuf_append_str(strbuf_t *sb, const char *s);
void jbuf_append_kv_str(strbuf_t *sb, const char *key, const char *val, bool comma);
void jbuf_append_kv_int(strbuf_t *sb, const char *key, long long val, bool comma);
void jbuf_append_kv_bool(strbuf_t *sb, const char *key, bool val, bool comma);

#endif
