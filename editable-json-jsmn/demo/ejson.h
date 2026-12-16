#ifndef EJSON_H
#define EJSON_H

#include <stddef.h>

/*
 * ejson -- an editable JSON object model built on a parse-only tokenizer.
 *
 * The model wraps jsmn's flat token array and treats it as the mutable
 * structure. A single growable byte arena holds the original JSON followed
 * by any strings appended during edits; tokens point into that arena by
 * offset. Mutations edit the token array in place and never rewrite JSON
 * text until serialize or compact is called.
 *
 * The root of every ejson is a JSON object. Values are read and written as
 * C strings (unescaped); the model handles JSON escaping at the boundary.
 */

/* status codes returned by the mutating calls */
enum {
    EJSON_OK            =  0,
    EJSON_ERR           = -1,
    EJSON_ERR_NOMEM     = -2,
    EJSON_ERR_PROTECTED = -3   /* name is reserved or needs an internal path */
};

/* name markers that drive the policy layer */
#define EJSON_PROTECT_MARK  '%'   /* leading: reserved, internal-only key */
#define EJSON_TOMB_MARK     '!'   /* leading: tombstone for key after it */
#define EJSON_REF_MARK      '~'   /* trailing: value is a path-id reference */

/* longest accepted reference path-id, including the terminator */
#define EJSON_PATH_MAX 256

typedef struct ejson ejson;

/* lifecycle */
ejson *ejson_new(void);
ejson *ejson_new_from_json(const char *json);
void   ejson_free(ejson *o);

/* reads return a borrowed, NUL-terminated, unescaped value that stays valid
 * until the next mutation of the same object or ejson_free. A dotted name
 * walks nested objects: "a.b.c". */
const char *ejson_get(ejson *o, const char *name);

/* writes. The value is stored JSON-escaped; name must not use a marker. */
int ejson_set(ejson *o, const char *name, const char *value);
int ejson_set_int(ejson *o, const char *name, long value);
int ejson_delete(ejson *o, const char *name);

/* reference keys (stored under "<name>~"). The value must be a path-id:
 * non-empty, shorter than EJSON_PATH_MAX, no controls/space/quote/backslash. */
int         ejson_set_ref(ejson *o, const char *name, const char *pathid);
const char *ejson_get_ref(ejson *o, const char *name);
int         ejson_delete_ref(ejson *o, const char *name);
int         ejson_is_ref(const char *name);

/* true if a prototype-aware delete has shadowed this key locally */
int ejson_is_tombstoned(ejson *o, const char *name);

/* set the object's prototype parent to a store path-id (writes "%parent~").
 * This is the sanctioned way to touch a protected key. */
int ejson_set_parent(ejson *o, const char *pathid);

/* serialize the live token array to JSON. On EJSON_ERR_NOMEM the buffer was
 * too small; out_len (if given) is set on success. */
int ejson_serialize(ejson *o, char *buf, size_t len, size_t *out_len);

/* fold all appended edits back into one clean buffer and re-parse. Resets
 * the dirty flag and reclaims arena slack. */
int ejson_compact(ejson *o);

/* true if the object has unsaved edits since load or the last compact */
int ejson_dirty(ejson *o);

/* iterate scalar (string/primitive) properties in document order. Keys that
 * carry a marker and non-scalar values are skipped. */
typedef struct ejson_iter ejson_iter;
ejson_iter *ejson_iter_begin(ejson *o);
int         ejson_iter_next(ejson_iter *it, const char **key, const char **value);
void        ejson_iter_end(ejson_iter *it);

/*
 * Prototype store.
 *
 * A flat registry of named objects. An object whose "%parent~" reference
 * names another object in the same store inherits that object's properties.
 * ejson_resolve walks the chain; a local value shadows an inherited one, and
 * a tombstone stops the walk so a deleted key does not reappear from a parent.
 */
typedef struct ejson_store ejson_store;

ejson_store *ejson_store_new(void);
void         ejson_store_free(ejson_store *s);

/* register o under id. The store borrows o; it does not take ownership and
 * does not free it. Replacing an id just repoints it. */
int    ejson_store_put(ejson_store *s, const char *id, ejson *o);
ejson *ejson_store_get(ejson_store *s, const char *id);

/* inheritance-aware read: the effective value of name for o, following the
 * %parent~ chain. Returns NULL if absent or tombstoned along the chain. The
 * returned pointer is borrowed from whichever object supplied the value. */
const char *ejson_resolve(ejson_store *s, ejson *o, const char *name);

#endif /* EJSON_H */
