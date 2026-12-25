/* runconf.h : an image's run configuration, as recorded by joci.
 *
 * The blob is line-based text: a "runconf 1" magic line, then "arg <value>",
 * "env <NAME=value>", "cwd <path>" and "user <name>" lines. Values run to the
 * end of the line with backslash escapes for '\\', '\n' and '\r', so an
 * argument such as nginx's "daemon off;" survives as one argv entry. The host
 * parses it here so the VMM never sees container JSON. */
#ifndef RUNCONF_H
#define RUNCONF_H

#include <stddef.h>

struct runconf {
    char **arg;                     /* entrypoint plus default arguments */
    int narg, caparg;
    char **env;                     /* "NAME=value" strings, in order */
    int nenv, capenv;
    char *cwd;                      /* or NULL */
    char *user;                     /* or NULL; recorded, not enforced */
};

/* Parse a runconf blob. Returns 0 on success, -1 on malformed input. */
int runconf_parse(const char *text, size_t len, struct runconf *rc);
void runconf_free(struct runconf *rc);

/* Set NAME's value from a "NAME=value" string: replaces the existing entry
 * in place when present, otherwise appends. Returns 0, or -1 when the string
 * has no valid name. */
int runconf_set_env(struct runconf *rc, const char *kv);

/* The value of NAME in rc's environment, or NULL. */
const char *runconf_env_get(const struct runconf *rc, const char *name);

#endif /* RUNCONF_H */
