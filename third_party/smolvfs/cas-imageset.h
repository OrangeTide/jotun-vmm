/* cas-imageset.h : a manifest object naming one root tree per variant.
 *
 * An imageset is a small text object stored in the CAS. It names one root
 * tree per variant (for example one per architecture) of the same logical
 * image and, in format version 2, may name one run-configuration blob per
 * variant. The object's own hash is the image identity.
 *
 * This header is the single implementation of the format. The walker
 * (cas_imageset_walk) validates a manifest and visits every hash it names;
 * garbage collection and fsck go through it, so every reachability consumer
 * agrees on exactly the hashes an imageset names. imageset_parse gives
 * application code the same format as structured fields with per-variant
 * accessors.
 */
#ifndef CAS_IMAGESET_H
#define CAS_IMAGESET_H

#include "cas.h"

#include <stddef.h>

#define IMAGESET_MAGIC      "imageset"
#define CAS_IMAGESET_TYPE   "imageset"

/* Version 1 may name root trees only. Version 2 additionally permits a
 * per-variant "config <variant> <hash>" row. A writer that records no
 * configuration emits version 1; one that does emits version 2. Parsers in
 * this tree accept both versions. An older tool that accepts only version 1
 * refuses a version 2 image rather than walk it incompletely, which is the
 * desired failure mode for tools that do not know about config rows. */
#define IMAGESET_VERSION            1
#define IMAGESET_VERSION_MAX        2

#define IMAGESET_MAXVARIANT         8
#define IMAGESET_VARIANTLEN         16
#define IMAGESET_HASHLEN            (CAS_HASH_HEX + 1)
#define IMAGESET_UPSTREAM_MAX       1024
#define IMAGESET_IMPORTER_MAX       64

struct imageset_variant {
    char variant[IMAGESET_VARIANTLEN];
    char root[IMAGESET_HASHLEN];
    char config[IMAGESET_HASHLEN];  /* empty when the variant has no config */
};

struct imageset {
    int version;                    /* from the "imageset <n>" magic line */
    char name[64];                  /* the "name" field, or "" */
    char ver[64];                   /* the "version" field, or "" */
    char upstream[IMAGESET_UPSTREAM_MAX];   /* free-form origin reference */
    char importer[IMAGESET_IMPORTER_MAX];   /* free-form producing tool */
    struct imageset_variant variants[IMAGESET_MAXVARIANT];
    int nvariant;
};

/* Parse an imageset text object into *im. Returns 0 on success and -1 if the
 * magic line is missing, the version is unsupported, a relevant row is
 * malformed or duplicated, or a config row names an unknown variant.
 * Fields are "key value" lines; a line beginning with whitespace folds onto
 * the previous field and is ignored here, and a blank line is ignored.
 * Unknown keys are ignored so the format can grow. */
int imageset_parse(const char *text, size_t len, struct imageset *im);

/* Return the root tree hash for variant, or NULL if there is no such
 * variant. */
const char *imageset_root_for(const struct imageset *im, const char *variant);

/* Return the run-configuration blob hash for variant, or NULL if there is no
 * such variant or no config row for it. */
const char *imageset_config_for(const struct imageset *im,
                                const char *variant);

/* Hashes named by an imageset, in the order their rows appear. */
enum cas_imageset_ref_kind {
    CAS_IMAGESET_REF_VARIANT = 0,   /* a per-variant root tree */
    CAS_IMAGESET_REF_CONFIG = 1,    /* a per-variant run configuration */
};

/* Visit callback. Return nonzero to stop the walk. */
typedef int (*cas_imageset_ref_fn)(enum cas_imageset_ref_kind kind,
                                   const char *variant, const char *hash,
                                   void *ctx);

/* Validate an imageset object and visit every hash it names: each variant
 * root and each config blob. Returns CAS_OK, CAS_ERR if the object is
 * malformed or a visit callback stops the walk, or CAS_ENOMEM. */
int cas_imageset_walk(const void *data, size_t len,
                      cas_imageset_ref_fn fn, void *ctx);

#endif /* CAS_IMAGESET_H */
