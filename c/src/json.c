#include "json.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *p;
    const char *end;
} jcur_t;

static void skip_ws(jcur_t *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n')) {
        c->p++;
    }
}

static int hex_val(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static bool peek_u4(const char *p, const char *end, uint32_t *out) {
    if (end - p < 4) return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        int h = hex_val(p[i]);
        if (h < 0) return false;
        v = (v << 4) | (uint32_t)h;
    }
    *out = v;
    return true;
}

static void append_utf8(strbuf_t *sb, uint32_t cp) {
    char buf[4];
    size_t n = 0;
    if (cp <= 0x7F) {
        buf[0] = (char)cp; n = 1;
    } else if (cp <= 0x7FF) {
        buf[0] = (char)(0xC0 | (cp >> 6));
        buf[1] = (char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp <= 0xFFFF) {
        buf[0] = (char)(0xE0 | (cp >> 12));
        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        buf[0] = (char)(0xF0 | (cp >> 18));
        buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    }
    strbuf_append(sb, buf, n);
}

static char *parse_string(jcur_t *c) {
    if (c->p >= c->end || *c->p != '"') return NULL;
    c->p++;
    strbuf_t sb;
    strbuf_init(&sb, 64);
    while (c->p < c->end) {
        /* Bulk scan unescaped span */
        const char *start = c->p;
        while (c->p < c->end && *c->p != '"' && *c->p != '\\') {
            if ((unsigned char)*c->p < 0x20) { strbuf_free(&sb); return NULL; }
            c->p++;
        }
        if (c->p > start && !strbuf_append(&sb, start, (size_t)(c->p - start))) {
            strbuf_free(&sb);
            return NULL;
        }
        if (c->p >= c->end) break;
        if (*c->p == '"') {
            c->p++;
            return sb.data;
        }
        /* Escape sequence */
        c->p++; /* '\\' */
        if (c->p >= c->end) { strbuf_free(&sb); return NULL; }
        char esc = *c->p++;
        switch (esc) {
        case '"':  strbuf_append_lit(&sb, "\""); break;
        case '\\': strbuf_append_lit(&sb, "\\"); break;
        case '/':  strbuf_append_lit(&sb, "/"); break;
        case 'b':  strbuf_append_lit(&sb, "\b"); break;
        case 'f':  strbuf_append_lit(&sb, "\f"); break;
        case 'n':  strbuf_append_lit(&sb, "\n"); break;
        case 'r':  strbuf_append_lit(&sb, "\r"); break;
        case 't':  strbuf_append_lit(&sb, "\t"); break;
        case 'u': {
            uint32_t cp = 0;
            if (!peek_u4(c->p, c->end, &cp)) { strbuf_free(&sb); return NULL; }
            c->p += 4;
            if (cp == 0) {
                /* Avoid embedding interior NUL inside C strings */
                cp = 0xFFFD;
            } else if (cp >= 0xD800 && cp <= 0xDBFF) {
                if (c->end - c->p < 6 || c->p[0] != '\\' || c->p[1] != 'u') {
                    strbuf_free(&sb);
                    return NULL;
                }
                uint32_t lo = 0;
                if (!peek_u4(c->p + 2, c->end, &lo) || lo < 0xDC00 || lo > 0xDFFF) {
                    strbuf_free(&sb);
                    return NULL;
                }
                c->p += 6;
                cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                strbuf_free(&sb);
                return NULL;
            }
            append_utf8(&sb, cp);
            break;
        }
        default: strbuf_free(&sb); return NULL;
        }
    }
    strbuf_free(&sb);
    return NULL;
}

static jval_t *parse_value(jcur_t *c, int depth);

static jval_t *parse_array(jcur_t *c, int depth) {
    c->p++; /* '[' */
    jval_t *v = calloc(1, sizeof(jval_t));
    if (!v) return NULL;
    v->type = JSON_ARRAY;
    size_t cap = 0;
    skip_ws(c);
    if (c->p < c->end && *c->p == ']') { c->p++; return v; }
    while (c->p < c->end) {
        jval_t *item = parse_value(c, depth + 1);
        if (!item) { json_free(v); return NULL; }
        if (v->u.arr.count == cap) {
            cap = cap ? cap * 2 : 8;
            jval_t **ni = realloc(v->u.arr.items, cap * sizeof(jval_t *));
            if (!ni) { json_free(item); json_free(v); return NULL; }
            v->u.arr.items = ni;
        }
        v->u.arr.items[v->u.arr.count++] = item;
        skip_ws(c);
        if (c->p < c->end && *c->p == ',') { c->p++; continue; }
        if (c->p < c->end && *c->p == ']') { c->p++; return v; }
        break;
    }
    json_free(v);
    return NULL;
}

static jval_t *parse_object(jcur_t *c, int depth) {
    c->p++; /* '{' */
    jval_t *v = calloc(1, sizeof(jval_t));
    if (!v) return NULL;
    v->type = JSON_OBJECT;
    size_t cap = 0;
    skip_ws(c);
    if (c->p < c->end && *c->p == '}') { c->p++; return v; }
    while (c->p < c->end) {
        skip_ws(c);
        char *key = parse_string(c);
        if (!key) { json_free(v); return NULL; }
        skip_ws(c);
        if (c->p >= c->end || *c->p != ':') { free(key); json_free(v); return NULL; }
        c->p++;
        jval_t *val = parse_value(c, depth + 1);
        if (!val) { free(key); json_free(v); return NULL; }
        if (v->u.obj.count == cap) {
            cap = cap ? cap * 2 : 8;
            char **nk = realloc(v->u.obj.keys, cap * sizeof(char *));
            if (!nk) { free(key); json_free(val); json_free(v); return NULL; }
            v->u.obj.keys = nk;
            jval_t **nv = realloc(v->u.obj.vals, cap * sizeof(jval_t *));
            if (!nv) { free(key); json_free(val); json_free(v); return NULL; }
            v->u.obj.vals = nv;
        }
        v->u.obj.keys[v->u.obj.count] = key;
        v->u.obj.vals[v->u.obj.count] = val;
        v->u.obj.count++;
        skip_ws(c);
        if (c->p < c->end && *c->p == ',') { c->p++; continue; }
        if (c->p < c->end && *c->p == '}') { c->p++; return v; }
        break;
    }
    json_free(v);
    return NULL;
}

static jval_t *parse_number(jcur_t *c) {
    const char *start = c->p;
    if (c->p < c->end && *c->p == '-') c->p++;
    if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return NULL;
    if (*c->p == '0') {
        c->p++;
    } else {
        while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
    }
    bool is_float = false;
    if (c->p < c->end && *c->p == '.') {
        is_float = true;
        c->p++;
        if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return NULL;
        while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
    }
    if (c->p < c->end && (*c->p == 'e' || *c->p == 'E')) {
        is_float = true;
        c->p++;
        if (c->p < c->end && (*c->p == '+' || *c->p == '-')) c->p++;
        if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return NULL;
        while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
    }

    size_t n = (size_t)(c->p - start);
    char tmp[64];
    if (n >= sizeof(tmp)) return NULL;
    memcpy(tmp, start, n);
    tmp[n] = '\0';

    jval_t *v = calloc(1, sizeof(jval_t));
    if (!v) return NULL;
    v->type = JSON_NUMBER;
    if (!is_float) {
        errno = 0;
        char *ep = NULL;
        long long iv = strtoll(tmp, &ep, 10);
        if (errno == 0 && ep == tmp + n) {
            v->is_int = true;
            v->u.i = (int64_t)iv;
            return v;
        }
    }
    v->is_int = false;
    v->u.num = strtod(tmp, NULL);
    return v;
}

static jval_t *parse_value(jcur_t *c, int depth) {
    if (depth > 48) return NULL;
    skip_ws(c);
    if (c->p >= c->end) return NULL;
    char ch = *c->p;
    if (ch == '{') return parse_object(c, depth);
    if (ch == '[') return parse_array(c, depth);
    if (ch == '"') {
        char *s = parse_string(c);
        if (!s) return NULL;
        jval_t *v = calloc(1, sizeof(jval_t));
        if (!v) { free(s); return NULL; }
        v->type = JSON_STRING;
        v->u.str = s;
        return v;
    }
    if (ch == 't' && c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) {
        c->p += 4;
        jval_t *v = calloc(1, sizeof(jval_t));
        if (v) { v->type = JSON_BOOL; v->u.b = true; }
        return v;
    }
    if (ch == 'f' && c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) {
        c->p += 5;
        jval_t *v = calloc(1, sizeof(jval_t));
        if (v) { v->type = JSON_BOOL; v->u.b = false; }
        return v;
    }
    if (ch == 'n' && c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) {
        c->p += 4;
        jval_t *v = calloc(1, sizeof(jval_t));
        if (v) v->type = JSON_NULL;
        return v;
    }
    if (ch == '-' || isdigit((unsigned char)ch)) {
        return parse_number(c);
    }
    return NULL;
}

jval_t *json_parse(const char *text, size_t len) {
    if (!text) return NULL;
    jcur_t c = {text, text + len};
    jval_t *v = parse_value(&c, 0);
    if (!v) return NULL;
    skip_ws(&c);
    if (c.p != c.end) {
        json_free(v);
        return NULL;
    }
    return v;
}

void json_free(jval_t *v) {
    if (!v) return;
    switch (v->type) {
    case JSON_STRING:
        free(v->u.str);
        break;
    case JSON_ARRAY:
        for (size_t i = 0; i < v->u.arr.count; i++) json_free(v->u.arr.items[i]);
        free(v->u.arr.items);
        break;
    case JSON_OBJECT:
        for (size_t i = 0; i < v->u.obj.count; i++) {
            free(v->u.obj.keys[i]);
            json_free(v->u.obj.vals[i]);
        }
        free(v->u.obj.keys);
        free(v->u.obj.vals);
        break;
    default:
        break;
    }
    free(v);
}

const jval_t *json_get(const jval_t *obj, const char *key) {
    if (!obj || obj->type != JSON_OBJECT || !key) return NULL;
    for (size_t i = 0; i < obj->u.obj.count; i++) {
        if (strcmp(obj->u.obj.keys[i], key) == 0) return obj->u.obj.vals[i];
    }
    return NULL;
}

const char *json_get_str(const jval_t *obj, const char *key) {
    const jval_t *v = json_get(obj, key);
    return (v && v->type == JSON_STRING) ? v->u.str : NULL;
}

double json_get_num(const jval_t *obj, const char *key, double def) {
    const jval_t *v = json_get(obj, key);
    if (!v || v->type != JSON_NUMBER) return def;
    return v->is_int ? (double)v->u.i : v->u.num;
}

int64_t json_get_int64(const jval_t *obj, const char *key, int64_t def) {
    const jval_t *v = json_get(obj, key);
    if (!v || v->type != JSON_NUMBER) return def;
    return v->is_int ? v->u.i : (int64_t)v->u.num;
}

bool json_get_bool(const jval_t *obj, const char *key, bool def) {
    const jval_t *v = json_get(obj, key);
    return (v && v->type == JSON_BOOL) ? v->u.b : def;
}

const jval_t *json_at(const jval_t *arr, size_t idx) {
    if (!arr || arr->type != JSON_ARRAY || idx >= arr->u.arr.count) return NULL;
    return arr->u.arr.items[idx];
}

void jbuf_append_str(strbuf_t *sb, const char *s) {
    strbuf_append_lit(sb, "\"");
    if (s) {
        const unsigned char *p = (const unsigned char *)s;
        while (*p) {
            const unsigned char *run = p;
            while (*p && *p != '"' && *p != '\\' && *p >= 0x20) p++;
            if (p > run) strbuf_append(sb, (const char *)run, (size_t)(p - run));
            if (!*p) break;
            unsigned char ch = *p++;
            switch (ch) {
            case '"':  strbuf_append_lit(sb, "\\\""); break;
            case '\\': strbuf_append_lit(&(*sb), "\\\\"); break;
            case '\b': strbuf_append_lit(sb, "\\b"); break;
            case '\f': strbuf_append_lit(sb, "\\f"); break;
            case '\n': strbuf_append_lit(sb, "\\n"); break;
            case '\r': strbuf_append_lit(sb, "\\r"); break;
            case '\t': strbuf_append_lit(sb, "\\t"); break;
            default:   strbuf_appendf(sb, "\\u%04x", ch); break;
            }
        }
    }
    strbuf_append_lit(sb, "\"");
}

void jbuf_append_kv_str(strbuf_t *sb, const char *key, const char *val, bool comma) {
    if (comma) strbuf_append_lit(sb, ",");
    jbuf_append_str(sb, key);
    strbuf_append_lit(sb, ":");
    jbuf_append_str(sb, val);
}

void jbuf_append_kv_int(strbuf_t *sb, const char *key, long long val, bool comma) {
    if (comma) strbuf_append_lit(sb, ",");
    jbuf_append_str(sb, key);
    strbuf_appendf(sb, ":%lld", val);
}

void jbuf_append_kv_bool(strbuf_t *sb, const char *key, bool val, bool comma) {
    if (comma) strbuf_append_lit(sb, ",");
    jbuf_append_str(sb, key);
    if (val) strbuf_append_lit(sb, ":true");
    else strbuf_append_lit(sb, ":false");
}
