/* json.c : strict minimal JSON parser for the OCI importer. */

#include "json.h"

#include <stdlib.h>
#include <string.h>

#define JSON_MAX_DEPTH 128

struct parser {
    const unsigned char *p;
    const unsigned char *end;
};

static void skip_ws(struct parser *ps);
static struct json *parse_value(struct parser *ps, int depth);

static struct json *
new_node(enum json_type type)
{
    struct json *j = calloc(1, sizeof *j);
    if (j)
        j->type = type;
    return j;
}

void
json_free(struct json *j)
{
    if (!j)
        return;
    free(j->str);
    for (size_t i = 0; i < j->len; i++) {
        json_free(j->items[i]);
        if (j->keys)
            free(j->keys[i]);
    }
    free(j->items);
    free(j->keys);
    free(j);
}

static int
push(struct json *j, char *key, struct json *item)
{
    if (j->len == j->cap) {
        size_t cap = j->cap ? j->cap * 2 : 8;
        struct json **items = realloc(j->items, cap * sizeof *items);
        if (!items)
            return -1;
        j->items = items;
        if (j->type == JSON_OBJ) {
            char **keys = realloc(j->keys, cap * sizeof *keys);
            if (!keys)
                return -1;
            j->keys = keys;
        }
        j->cap = cap;
    }
    if (j->type == JSON_OBJ)
        j->keys[j->len] = key;
    j->items[j->len++] = item;
    return 0;
}

static void
skip_ws(struct parser *ps)
{
    while (ps->p < ps->end) {
        unsigned char c = *ps->p;
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
            break;
        ps->p++;
    }
}

static int
hexval(unsigned char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

struct strbuf {
    char *buf;
    size_t len, cap;
};

static int
sb_putc(struct strbuf *sb, unsigned char c)
{
    if (sb->len + 1 >= sb->cap) {
        size_t cap = sb->cap ? sb->cap * 2 : 32;
        char *buf = realloc(sb->buf, cap);
        if (!buf)
            return -1;
        sb->buf = buf;
        sb->cap = cap;
    }
    sb->buf[sb->len++] = (char)c;
    sb->buf[sb->len] = '\0';
    return 0;
}

static int
sb_put_utf8(struct strbuf *sb, unsigned cp)
{
    if (cp < 0x80)
        return sb_putc(sb, (unsigned char)cp);
    if (cp < 0x800) {
        if (sb_putc(sb, (unsigned char)(0xc0 | (cp >> 6))) != 0)
            return -1;
        return sb_putc(sb, (unsigned char)(0x80 | (cp & 0x3f)));
    }
    if (cp < 0x10000) {
        if (sb_putc(sb, (unsigned char)(0xe0 | (cp >> 12))) != 0)
            return -1;
        if (sb_putc(sb, (unsigned char)(0x80 | ((cp >> 6) & 0x3f))) != 0)
            return -1;
        return sb_putc(sb, (unsigned char)(0x80 | (cp & 0x3f)));
    }
    if (sb_putc(sb, (unsigned char)(0xf0 | (cp >> 18))) != 0)
        return -1;
    if (sb_putc(sb, (unsigned char)(0x80 | ((cp >> 12) & 0x3f))) != 0)
        return -1;
    if (sb_putc(sb, (unsigned char)(0x80 | ((cp >> 6) & 0x3f))) != 0)
        return -1;
    return sb_putc(sb, (unsigned char)(0x80 | (cp & 0x3f)));
}

static int
parse_hex4(struct parser *ps, unsigned *out)
{
    if (ps->end - ps->p < 4)
        return -1;
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        int h = hexval(ps->p[i]);
        if (h < 0)
            return -1;
        v = v * 16 + (unsigned)h;
    }
    ps->p += 4;
    *out = v;
    return 0;
}

/* Parse a string literal; ps->p is at the opening quote. */
static char *
parse_string_raw(struct parser *ps)
{
    struct strbuf sb = { 0 };

    if (ps->p >= ps->end || *ps->p != '"')
        return NULL;
    ps->p++;
    for (;;) {
        if (ps->p >= ps->end)
            goto fail;
        unsigned char c = *ps->p++;
        if (c == '"')
            break;
        if (c < 0x20)
            goto fail;
        if (c != '\\') {
            if (sb_putc(&sb, c) != 0)
                goto fail;
            continue;
        }
        if (ps->p >= ps->end)
            goto fail;
        unsigned char e = *ps->p++;
        switch (e) {
        case '"': if (sb_putc(&sb, '"') != 0) goto fail; break;
        case '\\': if (sb_putc(&sb, '\\') != 0) goto fail; break;
        case '/': if (sb_putc(&sb, '/') != 0) goto fail; break;
        case 'b': if (sb_putc(&sb, '\b') != 0) goto fail; break;
        case 'f': if (sb_putc(&sb, '\f') != 0) goto fail; break;
        case 'n': if (sb_putc(&sb, '\n') != 0) goto fail; break;
        case 'r': if (sb_putc(&sb, '\r') != 0) goto fail; break;
        case 't': if (sb_putc(&sb, '\t') != 0) goto fail; break;
        case 'u': {
            unsigned cp;
            if (parse_hex4(ps, &cp) != 0)
                goto fail;
            if (cp >= 0xd800 && cp <= 0xdbff) {
                if (ps->end - ps->p < 2 || ps->p[0] != '\\' ||
                    ps->p[1] != 'u')
                    goto fail;
                ps->p += 2;
                unsigned lo;
                if (parse_hex4(ps, &lo) != 0 || lo < 0xdc00 || lo > 0xdfff)
                    goto fail;
                cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
            } else if (cp >= 0xdc00 && cp <= 0xdfff) {
                goto fail;
            }
            if (sb_put_utf8(&sb, cp) != 0)
                goto fail;
            break;
        }
        default:
            goto fail;
        }
    }
    if (!sb.buf && sb_putc(&sb, '\0') != 0)
        goto fail;
    return sb.buf;

fail:
    free(sb.buf);
    return NULL;
}

static struct json *
parse_string(struct parser *ps)
{
    struct json *j = new_node(JSON_STR);
    if (!j)
        return NULL;
    j->str = parse_string_raw(ps);
    if (!j->str) {
        json_free(j);
        return NULL;
    }
    return j;
}

static struct json *
parse_number(struct parser *ps)
{
    const unsigned char *start = ps->p;

    if (ps->p < ps->end && *ps->p == '-')
        ps->p++;
    if (ps->p >= ps->end)
        return NULL;
    if (*ps->p == '0') {
        ps->p++;
    } else if (*ps->p >= '1' && *ps->p <= '9') {
        while (ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9')
            ps->p++;
    } else {
        return NULL;
    }
    if (ps->p < ps->end && *ps->p == '.') {
        ps->p++;
        if (ps->p >= ps->end || *ps->p < '0' || *ps->p > '9')
            return NULL;
        while (ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9')
            ps->p++;
    }
    if (ps->p < ps->end && (*ps->p == 'e' || *ps->p == 'E')) {
        ps->p++;
        if (ps->p < ps->end && (*ps->p == '+' || *ps->p == '-'))
            ps->p++;
        if (ps->p >= ps->end || *ps->p < '0' || *ps->p > '9')
            return NULL;
        while (ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9')
            ps->p++;
    }

    struct json *j = new_node(JSON_NUM);
    if (!j)
        return NULL;
    size_t n = (size_t)(ps->p - start);
    j->str = malloc(n + 1);
    if (!j->str) {
        json_free(j);
        return NULL;
    }
    memcpy(j->str, start, n);
    j->str[n] = '\0';
    return j;
}

static int
consume(struct parser *ps, const char *lit)
{
    size_t n = strlen(lit);
    if ((size_t)(ps->end - ps->p) < n || memcmp(ps->p, lit, n) != 0)
        return -1;
    ps->p += n;
    return 0;
}

static struct json *
parse_array(struct parser *ps, int depth)
{
    struct json *j = new_node(JSON_ARR);
    if (!j)
        return NULL;
    ps->p++;                    /* [ */
    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == ']') {
        ps->p++;
        return j;
    }
    for (;;) {
        struct json *item = parse_value(ps, depth + 1);
        if (!item || push(j, NULL, item) != 0) {
            json_free(item);
            json_free(j);
            return NULL;
        }
        skip_ws(ps);
        if (ps->p >= ps->end) {
            json_free(j);
            return NULL;
        }
        if (*ps->p == ']') {
            ps->p++;
            return j;
        }
        if (*ps->p != ',') {
            json_free(j);
            return NULL;
        }
        ps->p++;
    }
}

static struct json *
parse_object(struct parser *ps, int depth)
{
    struct json *j = new_node(JSON_OBJ);
    if (!j)
        return NULL;
    ps->p++;                    /* { */
    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == '}') {
        ps->p++;
        return j;
    }
    for (;;) {
        skip_ws(ps);
        char *key = parse_string_raw(ps);
        if (!key) {
            json_free(j);
            return NULL;
        }
        skip_ws(ps);
        if (ps->p >= ps->end || *ps->p != ':') {
            free(key);
            json_free(j);
            return NULL;
        }
        ps->p++;
        struct json *val = parse_value(ps, depth + 1);
        if (!val || push(j, key, val) != 0) {
            free(key);
            json_free(val);
            json_free(j);
            return NULL;
        }
        skip_ws(ps);
        if (ps->p >= ps->end) {
            json_free(j);
            return NULL;
        }
        if (*ps->p == '}') {
            ps->p++;
            return j;
        }
        if (*ps->p != ',') {
            json_free(j);
            return NULL;
        }
        ps->p++;
    }
}

static struct json *
parse_value(struct parser *ps, int depth)
{
    if (depth > JSON_MAX_DEPTH)
        return NULL;
    skip_ws(ps);
    if (ps->p >= ps->end)
        return NULL;

    switch (*ps->p) {
    case '{': return parse_object(ps, depth);
    case '[': return parse_array(ps, depth);
    case '"': return parse_string(ps);
    case 't': {
        struct json *j;
        if (consume(ps, "true") != 0)
            return NULL;
        j = new_node(JSON_BOOL);
        if (j)
            j->boolean = 1;
        return j;
    }
    case 'f': {
        struct json *j;
        if (consume(ps, "false") != 0)
            return NULL;
        j = new_node(JSON_BOOL);
        if (j)
            j->boolean = 0;
        return j;
    }
    case 'n':
        if (consume(ps, "null") != 0)
            return NULL;
        return new_node(JSON_NULL);
    default:
        return parse_number(ps);
    }
}

struct json *
json_parse(const void *data, size_t len)
{
    struct parser ps = { data, (const unsigned char *)data + len };
    struct json *j = parse_value(&ps, 0);

    if (!j)
        return NULL;
    skip_ws(&ps);
    if (ps.p != ps.end) {
        json_free(j);
        return NULL;
    }
    return j;
}

struct json *
json_get(const struct json *obj, const char *key)
{
    if (!obj || obj->type != JSON_OBJ)
        return NULL;
    for (size_t i = 0; i < obj->len; i++)
        if (strcmp(obj->keys[i], key) == 0)
            return obj->items[i];
    return NULL;
}

const char *
json_str(const struct json *j)
{
    return (j && j->type == JSON_STR) ? j->str : NULL;
}

size_t
json_arr_len(const struct json *j)
{
    return (j && j->type == JSON_ARR) ? j->len : 0;
}

struct json *
json_arr_at(const struct json *j, size_t i)
{
    if (!j || j->type != JSON_ARR || i >= j->len)
        return NULL;
    return j->items[i];
}
