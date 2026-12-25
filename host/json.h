/* json.h : a small JSON parser for image manifests and configuration.
 *
 * The importer reads untrusted registry documents, so the parser is strict:
 * trailing input, bad escapes, unescaped control characters, and nesting
 * deeper than JSON_MAX_DEPTH are all errors. Numbers are kept as text; the
 * importer does not need their values. */
#ifndef JSON_H
#define JSON_H

#include <stddef.h>

enum json_type {
    JSON_NULL,
    JSON_BOOL,
    JSON_NUM,
    JSON_STR,
    JSON_ARR,
    JSON_OBJ,
};

struct json {
    enum json_type type;
    char *str;                      /* JSON_STR value, JSON_NUM text, or NULL */
    int boolean;                    /* JSON_BOOL */
    struct json **items;            /* JSON_ARR elements / JSON_OBJ values */
    char **keys;                    /* JSON_OBJ keys, parallel to items */
    size_t len, cap;
};

/* Parse a complete JSON document. Returns NULL on any error. The result is
 * freed with json_free. Input need not be NUL-terminated. */
struct json *json_parse(const void *data, size_t len);
void json_free(struct json *j);

/* Object member lookup, or NULL. */
struct json *json_get(const struct json *obj, const char *key);

/* Typed accessors with defaults: json_str returns NULL unless j is a string;
 * json_arr_len returns 0 unless j is an array; json_arr_at returns NULL when
 * out of range. */
const char *json_str(const struct json *j);
size_t json_arr_len(const struct json *j);
struct json *json_arr_at(const struct json *j, size_t i);

#endif /* JSON_H */
