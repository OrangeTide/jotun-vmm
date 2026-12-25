/* runconf.c : parse the line-based run-configuration blob joci records. */

#include "runconf.h"

#include <stdlib.h>
#include <string.h>

#define RUNCONF_MAX_WORDS 128
#define RUNCONF_MAX_VALUE 4096

static char *
xstrndup(const char *s, size_t n)
{
    char *p = malloc(n + 1);
    if (!p)
        return NULL;
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static int
valid_name(const char *s, size_t n)
{
    if (n == 0)
        return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        int alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    c == '_';
        int digit = c >= '0' && c <= '9';
        if (!alpha && !(digit && i > 0))
            return 0;
    }
    return 1;
}

static int
push_word(char ***arr, int *n, int *cap, char *word)
{
    if (*n >= RUNCONF_MAX_WORDS)
        return -1;
    if (*n == *cap) {
        int newcap = *cap ? *cap * 2 : 8;
        char **v = realloc(*arr, (size_t)newcap * sizeof *v);
        if (!v)
            return -1;
        *arr = v;
        *cap = newcap;
    }
    (*arr)[(*n)++] = word;
    return 0;
}

/* Unescape one value span into a fresh string. */
static char *
unescape(const char *s, size_t n)
{
    char *out = malloc(n + 1);
    size_t w = 0;

    if (!out)
        return NULL;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c != '\\') {
            out[w++] = c;
            continue;
        }
        if (++i >= n) {
            free(out);
            return NULL;
        }
        switch (s[i]) {
        case '\\': out[w++] = '\\'; break;
        case 'n': out[w++] = '\n'; break;
        case 'r': out[w++] = '\r'; break;
        default:
            free(out);
            return NULL;
        }
    }
    out[w] = '\0';
    return out;
}

void
runconf_free(struct runconf *rc)
{
    if (!rc)
        return;
    for (int i = 0; i < rc->narg; i++)
        free(rc->arg[i]);
    for (int i = 0; i < rc->nenv; i++)
        free(rc->env[i]);
    free(rc->arg);
    free(rc->env);
    free(rc->cwd);
    free(rc->user);
    memset(rc, 0, sizeof *rc);
}

int
runconf_parse(const char *text, size_t len, struct runconf *rc)
{
    size_t pos = 0;
    int seen_magic = 0;

    memset(rc, 0, sizeof *rc);
    if (!text)
        return -1;

    while (pos < len) {
        size_t start = pos;
        while (pos < len && text[pos] != '\n')
            pos++;
        size_t end = pos;
        if (pos < len)
            pos++;
        while (end > start && text[end - 1] == '\r')
            end--;
        if (end == start)
            continue;

        const char *line = text + start;
        size_t llen = end - start;

        if (!seen_magic) {
            if (llen != 9 || memcmp(line, "runconf 1", 9) != 0) {
                runconf_free(rc);
                return -1;
            }
            seen_magic = 1;
            continue;
        }

        /* Every field is "<key> <value>"; the value may itself be empty only
         * for arg/env lines joci writes with a trailing value. */
        const char *sp = memchr(line, ' ', llen);
        if (!sp) {
            runconf_free(rc);
            return -1;
        }
        size_t klen = (size_t)(sp - line);
        const char *val = sp + 1;
        size_t vlen = llen - klen - 1;
        if (vlen > RUNCONF_MAX_VALUE) {
            runconf_free(rc);
            return -1;
        }
        char *value = unescape(val, vlen);
        if (!value) {
            runconf_free(rc);
            return -1;
        }

        if (klen == 3 && memcmp(line, "arg", 3) == 0) {
            if (push_word(&rc->arg, &rc->narg, &rc->caparg, value) != 0) {
                free(value);
                runconf_free(rc);
                return -1;
            }
        } else if (klen == 3 && memcmp(line, "env", 3) == 0) {
            const char *eq = strchr(value, '=');
            if (!eq || !valid_name(value, (size_t)(eq - value)) ||
                push_word(&rc->env, &rc->nenv, &rc->capenv, value) != 0) {
                free(value);
                runconf_free(rc);
                return -1;
            }
        } else if (klen == 3 && memcmp(line, "cwd", 3) == 0) {
            free(rc->cwd);
            rc->cwd = value;
        } else if (klen == 4 && memcmp(line, "user", 4) == 0) {
            free(rc->user);
            rc->user = value;
        } else {
            free(value);
            runconf_free(rc);
            return -1;
        }
    }

    if (!seen_magic) {
        runconf_free(rc);
        return -1;
    }
    return 0;
}

int
runconf_set_env(struct runconf *rc, const char *kv)
{
    const char *eq;
    size_t nlen;
    char *copy;

    if (!rc || !kv)
        return -1;
    eq = strchr(kv, '=');
    if (!eq || !valid_name(kv, (size_t)(eq - kv)))
        return -1;
    nlen = (size_t)(eq - kv);
    for (int i = 0; i < rc->nenv; i++) {
        const char *e = strchr(rc->env[i], '=');
        if (e && (size_t)(e - rc->env[i]) == nlen &&
            memcmp(rc->env[i], kv, nlen) == 0) {
            copy = xstrndup(kv, strlen(kv));
            if (!copy)
                return -1;
            free(rc->env[i]);
            rc->env[i] = copy;
            return 0;
        }
    }
    copy = xstrndup(kv, strlen(kv));
    if (!copy || push_word(&rc->env, &rc->nenv, &rc->capenv, copy) != 0) {
        free(copy);
        return -1;
    }
    return 0;
}

const char *
runconf_env_get(const struct runconf *rc, const char *name)
{
    size_t nlen;

    if (!rc || !name)
        return NULL;
    nlen = strlen(name);
    for (int i = 0; i < rc->nenv; i++) {
        const char *eq = strchr(rc->env[i], '=');
        if (eq && (size_t)(eq - rc->env[i]) == nlen &&
            memcmp(rc->env[i], name, nlen) == 0)
            return eq + 1;
    }
    return NULL;
}
