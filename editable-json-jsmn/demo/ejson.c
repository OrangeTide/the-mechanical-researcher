/* strdup is POSIX, not ISO C99; ask for it before any header is pulled in. */
#define _POSIX_C_SOURCE 200809L

#include "ejson.h"

#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* jsmn is header-only; pull the implementation in here as static symbols so
 * the whole tokenizer lives in this translation unit. */
#define JSMN_STATIC
#include "jsmn.h"

#define EJSON_INIT_TOKENS 64
#define EJSON_MAX_TOKENS  16384

/* sentinel returned by data_append on allocation failure */
#define DATA_APPEND_FAIL UINT_MAX

#ifdef EJSON_DEBUG
#define LOG_ERR(...) fprintf(stderr, "ejson: " __VA_ARGS__), fputc('\n', stderr)
#else
#define LOG_ERR(...) ((void)0)
#endif

struct ejson {
    bool dirty;

    /* data buffer -- original JSON followed by appended strings */
    unsigned json_len;      /* length of original/compacted JSON */
    unsigned data_used;     /* total bytes consumed in data */
    unsigned data_alloc;    /* allocated size of data */
    char *data;

    unsigned tokens_alloc;
    unsigned tokens_used;
    jsmntok_t *tokens;

    /* Per-token cache of unescaped string/primitive values, built on read.
     * Keeps the data buffer in its canonical escaped form (so serialize
     * never re-escapes) and makes repeat reads return identical bytes.
     * read_cache[i] is the NUL-terminated value for token i, or NULL.
     * Invalidated on every mutation and freed with the object. */
    char **read_cache;
    unsigned read_cache_len;
};

/* compare a jsmn token to a string of known length.
 * pass (size_t)-1 for slen to use strlen(s). */
static int
json_token_streq(const char *json, const jsmntok_t *t,
    const char *s, size_t slen)
{
    if (slen == (size_t)-1)
        slen = strlen(s);
    return slen == (size_t)(t->end - t->start)
        && strncmp(json + t->start, s, slen) == 0;
}

/* Unescape a string or primitive token into a freshly allocated,
 * NUL-terminated string. The input buffer is not modified, so the token keeps
 * its canonical escaped form. Returns NULL for a non-string/primitive token or
 * on OOM. The unescaped form is never longer than the source span. */
static char *
json_token_unescape_alloc(const char *json, const jsmntok_t *t)
{
    const char *src, *end;
    char *out, *dst;
    size_t span;

    if (t->type != JSMN_STRING && t->type != JSMN_PRIMITIVE)
        return NULL;

    span = (size_t)(t->end - t->start);
    out = malloc(span + 1);
    if (!out)
        return NULL;

    if (t->type == JSMN_PRIMITIVE) {
        memcpy(out, json + t->start, span);
        out[span] = '\0';
        return out;
    }

    src = json + t->start;
    end = json + t->end;
    dst = out;
    while (src < end) {
        if (*src == '\\' && src + 1 < end) {
            src++;
            switch (*src) {
            case '"':  *dst++ = '"';  break;
            case '\\': *dst++ = '\\'; break;
            case '/':  *dst++ = '/';  break;
            case 'b':  *dst++ = '\b'; break;
            case 'f':  *dst++ = '\f'; break;
            case 'n':  *dst++ = '\n'; break;
            case 'r':  *dst++ = '\r'; break;
            case 't':  *dst++ = '\t'; break;
            case 'u':
                /* \uXXXX -- pass through as-is for now */
                *dst++ = '\\';
                *dst++ = 'u';
                src++;
                continue;
            default:
                *dst++ = *src;
                break;
            }
            src++;
        } else {
            *dst++ = *src++;
        }
    }
    *dst = '\0';
    return out;
}

/* Free every cached unescaped value. Called on any mutation (token indices
 * shift) and on ejson_free. */
static void
read_cache_clear(ejson *o)
{
    unsigned i;

    if (!o->read_cache)
        return;
    for (i = 0; i < o->read_cache_len; i++)
        free(o->read_cache[i]);
    free(o->read_cache);
    o->read_cache = NULL;
    o->read_cache_len = 0;
}

/* Return the unescaped value of token index idx, caching it so repeat reads
 * return the identical pointer. Borrowed; valid until the next mutation or
 * ejson_free. Returns NULL for a non-string/primitive token or on OOM. */
static char *
token_cstr(ejson *o, int idx)
{
    jsmntok_t *t;
    char *s;

    if (idx < 0 || (unsigned)idx >= o->tokens_used)
        return NULL;
    t = &o->tokens[idx];
    if (t->type != JSMN_STRING && t->type != JSMN_PRIMITIVE)
        return NULL;

    if (o->read_cache_len <= (unsigned)idx) {
        unsigned newlen = o->tokens_alloc;
        char **nc;
        unsigned i;

        if (newlen <= (unsigned)idx)
            newlen = (unsigned)idx + 1;
        nc = realloc(o->read_cache, newlen * sizeof(*nc));
        if (!nc)
            return NULL;
        for (i = o->read_cache_len; i < newlen; i++)
            nc[i] = NULL;
        o->read_cache = nc;
        o->read_cache_len = newlen;
    }

    if (o->read_cache[idx])
        return o->read_cache[idx];

    s = json_token_unescape_alloc(o->data, t);
    if (!s)
        return NULL;
    o->read_cache[idx] = s;
    return s;
}

static int
ejson_parse(ejson *o)
{
    jsmn_parser p;

    if (!o || !o->data)
        return EJSON_ERR;

    /* the token array is about to be rebuilt; drop cached values keyed by
     * token index. */
    read_cache_clear(o);

    jsmn_init(&p);

    free(o->tokens);
    o->tokens = NULL;
    o->tokens_alloc = EJSON_INIT_TOKENS;

    for (;;) {
        jsmntok_t *tokens;
        int r;

        if (o->tokens_alloc > EJSON_MAX_TOKENS) {
            LOG_ERR("object too complex (>%d tokens)", EJSON_MAX_TOKENS);
            goto fail;
        }

        tokens = realloc(o->tokens, sizeof(*tokens) * o->tokens_alloc);
        if (!tokens) {
            LOG_ERR("failed to allocate %u tokens", o->tokens_alloc);
            goto fail;
        }
        o->tokens = tokens;

        r = jsmn_parse(&p, o->data, o->json_len, tokens, o->tokens_alloc);
        if (r >= 0) {
            /* The root must be a JSON object. Rejecting a non-object or
             * empty root here keeps the mutation paths (which assume
             * tokens[0] is an object) from walking past the token array
             * on a crafted record. */
            if (r == 0 || tokens[0].type != JSMN_OBJECT) {
                LOG_ERR("root is not a JSON object");
                goto fail;
            }
            o->tokens_used = r;
            return EJSON_OK;
        }
        if (r != JSMN_ERROR_NOMEM) {
            LOG_ERR("JSON parse error %d", r);
            goto fail;
        }

        o->tokens_alloc *= 2;
    }

fail:
    free(o->tokens);
    o->tokens = NULL;
    o->tokens_alloc = 0;
    o->tokens_used = 0;
    return EJSON_ERR;
}

/* append a NUL-terminated string to o->data, return its offset.
 * returns DATA_APPEND_FAIL on allocation failure. */
static unsigned
data_append(ejson *o, const char *s, unsigned slen)
{
    unsigned off;
    unsigned need = o->data_used + slen + 1;

    if (need > o->data_alloc) {
        unsigned new_alloc = o->data_alloc ? o->data_alloc * 2 : 128;
        char *new_data;

        while (new_alloc < need)
            new_alloc *= 2;
        new_data = realloc(o->data, new_alloc);
        if (!new_data)
            return DATA_APPEND_FAIL;
        o->data = new_data;
        o->data_alloc = new_alloc;
    }

    off = o->data_used;
    memcpy(o->data + off, s, slen);
    o->data[off + slen] = '\0';
    o->data_used += slen + 1;
    return off;
}

/* return the length of s when JSON-escaped (without surrounding quotes) */
static unsigned
escaped_len(const char *s, unsigned slen)
{
    unsigned len = 0;
    unsigned i;

    for (i = 0; i < slen; i++) {
        switch (s[i]) {
        case '"': case '\\': case '\n': case '\r': case '\t':
            len += 2;
            break;
        default:
            if ((unsigned char)s[i] < 0x20)
                len += 6;
            else
                len += 1;
        }
    }
    return len;
}

/* append a string to o->data with JSON escaping, return its offset.
 * returns DATA_APPEND_FAIL on allocation failure. */
static unsigned
data_append_escaped(ejson *o, const char *s, unsigned slen)
{
    unsigned elen = escaped_len(s, slen);
    unsigned off;
    unsigned need = o->data_used + elen + 1;
    unsigned i, pos;

    if (need > o->data_alloc) {
        unsigned new_alloc = o->data_alloc ? o->data_alloc * 2 : 128;
        char *new_data;

        while (new_alloc < need)
            new_alloc *= 2;
        new_data = realloc(o->data, new_alloc);
        if (!new_data)
            return DATA_APPEND_FAIL;
        o->data = new_data;
        o->data_alloc = new_alloc;
    }

    off = o->data_used;
    pos = off;
    for (i = 0; i < slen; i++) {
        char c = s[i];
        switch (c) {
        case '"':
            o->data[pos++] = '\\';
            o->data[pos++] = '"';
            break;
        case '\\':
            o->data[pos++] = '\\';
            o->data[pos++] = '\\';
            break;
        case '\n':
            o->data[pos++] = '\\';
            o->data[pos++] = 'n';
            break;
        case '\r':
            o->data[pos++] = '\\';
            o->data[pos++] = 'r';
            break;
        case '\t':
            o->data[pos++] = '\\';
            o->data[pos++] = 't';
            break;
        default:
            if ((unsigned char)c < 0x20) {
                pos += snprintf(o->data + pos, 7, "\\u%04x",
                    (unsigned char)c);
            } else {
                o->data[pos++] = c;
            }
        }
    }
    o->data[pos] = '\0';
    o->data_used = pos + 1;
    return off;
}

/* count tokens consumed by a token and its children */
static int
token_span(const jsmntok_t *t, unsigned count)
{
    int i, j;

    /* count is the number of tokens remaining. Guard against an exhausted
     * or underflowed (unsigned wrap) count so a malformed tree cannot drive
     * the recursion past the token array. */
    if ((int)count <= 0)
        return 0;

    switch (t->type) {
    case JSMN_PRIMITIVE:
    case JSMN_STRING:
        return 1;
    case JSMN_OBJECT:
        j = 1;
        for (i = 0; i < t->size; i++) {
            j += token_span(t + j, count - j); /* key */
            j += token_span(t + j, count - j); /* value */
        }
        return j;
    case JSMN_ARRAY:
        j = 1;
        for (i = 0; i < t->size; i++)
            j += token_span(t + j, count - j);
        return j;
    default:
        return 1;
    }
}

/* find property by name within the object at token index obj_tok.
 * name_len is the length to compare; pass (size_t)-1 to use strlen.
 * Returns the token index of the matching key, or -1 if not found. */
static int
find_prop_in(ejson *o, int obj_tok, const char *name, size_t name_len)
{
    const jsmntok_t *t;
    int i, pos;

    if (!o->tokens || o->tokens_used == 0)
        return -1;
    t = o->tokens;
    if (t[obj_tok].type != JSMN_OBJECT)
        return -1;

    if (name_len == (size_t)-1)
        name_len = strlen(name);

    pos = obj_tok + 1;
    for (i = 0; i < t[obj_tok].size; i++) {
        int val_span;

        if (json_token_streq(o->data, &t[pos], name, name_len))
            return pos;

        val_span = token_span(&t[pos + 1], o->tokens_used - pos - 1);
        pos += 1 + val_span;
    }
    return -1;
}

static int
find_prop(ejson *o, const char *name)
{
    return find_prop_in(o, 0, name, (size_t)-1);
}

/* ensure the token array has room for at least n more tokens */
static int
tokens_grow(ejson *o, unsigned n)
{
    unsigned need = o->tokens_used + n;
    unsigned new_alloc;
    jsmntok_t *new_tokens;

    if (need <= o->tokens_alloc)
        return EJSON_OK;

    new_alloc = o->tokens_alloc ? o->tokens_alloc : EJSON_INIT_TOKENS;
    while (new_alloc < need)
        new_alloc *= 2;

    new_tokens = realloc(o->tokens, sizeof(*new_tokens) * new_alloc);
    if (!new_tokens)
        return EJSON_ERR_NOMEM;

    o->tokens = new_tokens;
    o->tokens_alloc = new_alloc;
    return EJSON_OK;
}

/* append bytes to the output buffer, respecting the limit */
static int
buf_append(char *buf, size_t len, int pos, const char *src, int srclen)
{
    if (pos < 0)
        return pos;
    if ((size_t)(pos + srclen) < len)
        memcpy(buf + pos, src, srclen);
    return pos + srclen;
}

/* append bytes to the output buffer, escaping JSON metacharacters. Used for
 * keys, which are stored in the data buffer in raw (unescaped) form. String
 * values are already stored escaped, so they are emitted verbatim instead. */
static int
buf_append_escaped(char *buf, size_t len, int pos, const char *src, int srclen)
{
    int i;

    if (pos < 0)
        return pos;
    for (i = 0; i < srclen; i++) {
        unsigned char c = (unsigned char)src[i];

        switch (c) {
        case '"':
        case '\\':
            if ((size_t)(pos + 1) < len) {
                buf[pos] = '\\';
                buf[pos + 1] = c;
            }
            pos += 2;
            break;
        case '\n':
            if ((size_t)(pos + 1) < len) {
                buf[pos] = '\\';
                buf[pos + 1] = 'n';
            }
            pos += 2;
            break;
        case '\r':
            if ((size_t)(pos + 1) < len) {
                buf[pos] = '\\';
                buf[pos + 1] = 'r';
            }
            pos += 2;
            break;
        case '\t':
            if ((size_t)(pos + 1) < len) {
                buf[pos] = '\\';
                buf[pos + 1] = 't';
            }
            pos += 2;
            break;
        default:
            if (c < 0x20) {
                int n = snprintf(
                    (size_t)(pos + 6) < len ? buf + pos : NULL,
                    (size_t)(pos + 6) < len ? 7 : 0,
                    "\\u%04x", c);
                pos += n > 0 ? n : 6;
            } else {
                if ((size_t)pos < len)
                    buf[pos] = c;
                pos++;
            }
        }
    }
    return pos;
}

ejson *
ejson_new(void)
{
    ejson *o = calloc(1, sizeof(*o));

    if (!o) {
        LOG_ERR("failed to allocate object");
        return NULL;
    }

    /* synthetic empty-object root token */
    o->tokens = malloc(sizeof(jsmntok_t) * EJSON_INIT_TOKENS);
    if (!o->tokens) {
        free(o);
        return NULL;
    }
    o->tokens_alloc = EJSON_INIT_TOKENS;
    o->tokens_used = 1;
    o->tokens[0].type = JSMN_OBJECT;
    o->tokens[0].start = 0;
    o->tokens[0].end = 0;
    o->tokens[0].size = 0;

    return o;
}

ejson *
ejson_new_from_json(const char *json)
{
    size_t len = strlen(json);
    size_t alloc = len + 1;
    char *data;
    ejson *o;

    data = malloc(alloc);
    if (!data)
        return NULL;
    memcpy(data, json, alloc);

    o = calloc(1, sizeof(*o));
    if (!o) {
        free(data);
        LOG_ERR("failed to allocate object");
        return NULL;
    }
    o->json_len = len;
    o->data_used = alloc;
    o->data_alloc = alloc;
    o->data = data;

    if (ejson_parse(o) != EJSON_OK) {
        ejson_free(o);
        return NULL;
    }

    /* trim json_len to the actual JSON extent (root token end), so trailing
     * whitespace from file I/O is not preserved. */
    if (o->tokens_used > 0 && o->tokens[0].end > 0)
        o->json_len = (unsigned)o->tokens[0].end;

    return o;
}

void
ejson_free(ejson *o)
{
    if (!o)
        return;
    read_cache_clear(o);
    free(o->data);
    free(o->tokens);
    free(o);
}

int
ejson_dirty(ejson *o)
{
    return o ? (int)o->dirty : 0;
}

const char *
ejson_get(ejson *o, const char *name)
{
    int key_idx;
    const char *seg, *dot;
    int cur;

    if (!o || !name)
        return NULL;

    /* exact match at top level first (handles flat dotted keys) */
    key_idx = find_prop(o, name);
    if (key_idx >= 0)
        return token_cstr(o, key_idx + 1);

    /* walk nested objects along '.' separators */
    cur = 0;
    seg = name;
    while ((dot = strchr(seg, '.')) != NULL) {
        key_idx = find_prop_in(o, cur, seg, (size_t)(dot - seg));
        if (key_idx < 0)
            return NULL;
        cur = key_idx + 1;
        if (o->tokens[cur].type != JSMN_OBJECT)
            return NULL;
        seg = dot + 1;
    }

    if (cur == 0)
        return NULL;

    key_idx = find_prop_in(o, cur, seg, (size_t)-1);
    if (key_idx < 0)
        return NULL;
    return token_cstr(o, key_idx + 1);
}

static int
set_internal(ejson *o, const char *name, const char *value)
{
    unsigned val_off, val_len, esc_len;
    int key_idx;

    /* token indices are about to shift; invalidate cached reads */
    read_cache_clear(o);

    val_len = strlen(value);
    esc_len = escaped_len(value, val_len);
    val_off = data_append_escaped(o, value, val_len);
    if (val_off == DATA_APPEND_FAIL)
        return EJSON_ERR_NOMEM;

    key_idx = find_prop(o, name);
    if (key_idx >= 0) {
        /* update existing property: replace the value token in place */
        jsmntok_t *val_tok = &o->tokens[key_idx + 1];
        int old_span = token_span(val_tok, o->tokens_used - key_idx - 1);

        if (old_span > 1) {
            /* complex value: remove the extra tokens */
            int remove_count = old_span - 1;
            int src = key_idx + 1 + old_span;
            int remaining = o->tokens_used - src;

            memmove(&o->tokens[key_idx + 2], &o->tokens[src],
                sizeof(jsmntok_t) * remaining);
            o->tokens_used -= remove_count;
        }

        /* re-seat after the possible memmove */
        val_tok = &o->tokens[key_idx + 1];
        val_tok->type = JSMN_STRING;
        val_tok->start = val_off;
        val_tok->end = val_off + esc_len;
        val_tok->size = 0;
    } else {
        /* new property: append key and value tokens */
        unsigned key_off, key_len;
        int insert_pos, i;

        key_len = strlen(name);
        key_off = data_append(o, name, key_len);
        if (key_off == DATA_APPEND_FAIL)
            return EJSON_ERR_NOMEM;

        /* find the insertion point after all existing pairs */
        insert_pos = 1;
        for (i = 0; i < o->tokens[0].size; i++) {
            int vs = token_span(&o->tokens[insert_pos + 1],
                o->tokens_used - insert_pos - 1);
            insert_pos += 1 + vs;
        }

        if (tokens_grow(o, 2) != EJSON_OK)
            return EJSON_ERR_NOMEM;

        /* shift trailing tokens (if any) to make room */
        if (insert_pos < (int)o->tokens_used) {
            memmove(&o->tokens[insert_pos + 2], &o->tokens[insert_pos],
                sizeof(jsmntok_t) * (o->tokens_used - insert_pos));
        }

        o->tokens[insert_pos].type = JSMN_STRING;
        o->tokens[insert_pos].start = key_off;
        o->tokens[insert_pos].end = key_off + key_len;
        o->tokens[insert_pos].size = 1;

        o->tokens[insert_pos + 1].type = JSMN_STRING;
        o->tokens[insert_pos + 1].start = val_off;
        o->tokens[insert_pos + 1].end = val_off + esc_len;
        o->tokens[insert_pos + 1].size = 0;

        o->tokens_used += 2;
        o->tokens[0].size += 1;
    }

    o->dirty = true;
    return EJSON_OK;
}

static int
delete_internal(ejson *o, const char *name)
{
    int key_idx = find_prop(o, name);
    int val_span, total, remaining;

    if (key_idx < 0)
        return EJSON_OK;

    /* token indices are about to shift; invalidate cached reads */
    read_cache_clear(o);

    val_span = token_span(&o->tokens[key_idx + 1], o->tokens_used - key_idx - 1);
    total = 1 + val_span; /* key token + value token(s) */
    remaining = o->tokens_used - key_idx - total;

    if (remaining > 0) {
        memmove(&o->tokens[key_idx], &o->tokens[key_idx + total],
            sizeof(jsmntok_t) * remaining);
    }
    o->tokens_used -= total;
    o->tokens[0].size -= 1;
    o->dirty = true;
    return EJSON_OK;
}

/* build "!name" into out. Returns a heap pointer if name is long enough that
 * stack_buf can't hold it; NULL on allocation failure. The caller frees the
 * returned pointer only if it differs from stack_buf. */
static char *
tombstone_name(const char *name, char *stack_buf, size_t stack_len)
{
    size_t n = strlen(name);
    char *buf;

    if (n + 2 <= stack_len) {
        stack_buf[0] = EJSON_TOMB_MARK;
        memcpy(stack_buf + 1, name, n + 1);
        return stack_buf;
    }
    buf = malloc(n + 2);
    if (!buf)
        return NULL;
    buf[0] = EJSON_TOMB_MARK;
    memcpy(buf + 1, name, n + 1);
    return buf;
}

/* build "<name>~" into out. Same stack/heap contract as tombstone_name. */
static char *
ref_name(const char *name, char *stack_buf, size_t stack_len)
{
    size_t n = strlen(name);
    char *buf;

    if (n + 2 <= stack_len) {
        memcpy(stack_buf, name, n);
        stack_buf[n] = EJSON_REF_MARK;
        stack_buf[n + 1] = '\0';
        return stack_buf;
    }
    buf = malloc(n + 2);
    if (!buf)
        return NULL;
    memcpy(buf, name, n);
    buf[n] = EJSON_REF_MARK;
    buf[n + 1] = '\0';
    return buf;
}

/* A well-formed path-id is non-empty, shorter than EJSON_PATH_MAX, and free of
 * control characters, whitespace, and the JSON string hazards. */
static bool
ref_value_valid(const char *value)
{
    size_t n, i;

    if (!value)
        return false;
    n = strlen(value);
    if (n == 0 || n >= EJSON_PATH_MAX)
        return false;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)value[i];

        if (c < 0x20 || c == 0x7f)
            return false;
        if (c == ' ' || c == '\t')
            return false;
        if (c == '"' || c == '\\')
            return false;
    }
    return true;
}

int
ejson_is_ref(const char *name)
{
    size_t n;

    if (!name || name[0] == EJSON_TOMB_MARK)
        return 0;
    n = strlen(name);
    return n > 0 && name[n - 1] == EJSON_REF_MARK;
}

/* Delete name with prototype-aware tombstone semantics, no name protection.
 * Shared by the public delete calls. */
static int
delete_core(ejson *o, const char *name)
{
    char stack_buf[128];
    char *tomb;
    int rc;

    /* If this object has no prototype parent, a delete is a plain delete --
     * no tombstone needed because nothing would be inherited anyway. */
    if (find_prop(o, "%parent~") < 0 && find_prop(o, "%parent") < 0)
        return delete_internal(o, name);

    /* Prototype-aware delete: insert a tombstone so chain walking stops
     * here, and hard-delete any local value. */
    delete_internal(o, name);
    tomb = tombstone_name(name, stack_buf, sizeof(stack_buf));
    if (!tomb)
        return EJSON_ERR_NOMEM;
    rc = set_internal(o, tomb, "1");
    if (tomb != stack_buf)
        free(tomb);
    return rc;
}

int
ejson_set(ejson *o, const char *name, const char *value)
{
    char stack_buf[128];
    char *tomb;
    int rc;

    if (!o || !name || !value)
        return EJSON_ERR;
    if (name[0] == EJSON_PROTECT_MARK)
        return EJSON_ERR_PROTECTED;
    /* Callers must not drive tombstones directly. */
    if (name[0] == EJSON_TOMB_MARK)
        return EJSON_ERR_PROTECTED;
    /* Reference keys are written only through ejson_set_ref. */
    if (ejson_is_ref(name))
        return EJSON_ERR_PROTECTED;

    rc = set_internal(o, name, value);
    if (rc != EJSON_OK)
        return rc;

    /* Setting a value clears any prior tombstone for this key. */
    tomb = tombstone_name(name, stack_buf, sizeof(stack_buf));
    if (!tomb)
        return EJSON_ERR_NOMEM;
    delete_internal(o, tomb);
    if (tomb != stack_buf)
        free(tomb);
    return EJSON_OK;
}

int
ejson_set_int(ejson *o, const char *name, long value)
{
    char buf[32];

    snprintf(buf, sizeof(buf), "%ld", value);
    return ejson_set(o, name, buf);
}

int
ejson_delete(ejson *o, const char *name)
{
    if (!o || !name)
        return EJSON_ERR;
    if (name[0] == EJSON_PROTECT_MARK)
        return EJSON_ERR_PROTECTED;
    if (name[0] == EJSON_TOMB_MARK)
        return EJSON_ERR_PROTECTED;
    if (ejson_is_ref(name))
        return EJSON_ERR_PROTECTED;

    return delete_core(o, name);
}

int
ejson_is_tombstoned(ejson *o, const char *name)
{
    char stack_buf[128];
    char *tomb;
    int present;

    if (!o || !name || name[0] == EJSON_TOMB_MARK || name[0] == EJSON_PROTECT_MARK)
        return 0;
    tomb = tombstone_name(name, stack_buf, sizeof(stack_buf));
    if (!tomb)
        return 0;
    present = find_prop(o, tomb) >= 0;
    if (tomb != stack_buf)
        free(tomb);
    return present;
}

int
ejson_set_ref(ejson *o, const char *name, const char *pathid)
{
    char mk_buf[128], tomb_buf[128];
    char *mk, *tomb;
    int rc;

    if (!o || !name)
        return EJSON_ERR;
    if (name[0] == EJSON_PROTECT_MARK || name[0] == EJSON_TOMB_MARK)
        return EJSON_ERR_PROTECTED;
    if (!ref_value_valid(pathid))
        return EJSON_ERR;

    mk = ref_name(name, mk_buf, sizeof(mk_buf));
    if (!mk)
        return EJSON_ERR_NOMEM;
    rc = set_internal(o, mk, pathid);
    if (rc != EJSON_OK) {
        if (mk != mk_buf)
            free(mk);
        return rc;
    }

    /* Setting a reference clears any prior tombstone for its marked key. */
    tomb = tombstone_name(mk, tomb_buf, sizeof(tomb_buf));
    if (mk != mk_buf)
        free(mk);
    if (!tomb)
        return EJSON_ERR_NOMEM;
    delete_internal(o, tomb);
    if (tomb != tomb_buf)
        free(tomb);
    return EJSON_OK;
}

const char *
ejson_get_ref(ejson *o, const char *name)
{
    char stack_buf[128];
    char *mk;
    const char *val;

    if (!o || !name)
        return NULL;
    mk = ref_name(name, stack_buf, sizeof(stack_buf));
    if (!mk)
        return NULL;
    val = ejson_get(o, mk);
    if (mk != stack_buf)
        free(mk);
    return val;
}

int
ejson_delete_ref(ejson *o, const char *name)
{
    char stack_buf[128];
    char *mk;
    int rc;

    if (!o || !name)
        return EJSON_ERR;
    if (name[0] == EJSON_PROTECT_MARK || name[0] == EJSON_TOMB_MARK)
        return EJSON_ERR_PROTECTED;
    mk = ref_name(name, stack_buf, sizeof(stack_buf));
    if (!mk)
        return EJSON_ERR_NOMEM;
    rc = delete_core(o, mk);
    if (mk != stack_buf)
        free(mk);
    return rc;
}

int
ejson_set_parent(ejson *o, const char *pathid)
{
    if (!o || !ref_value_valid(pathid))
        return EJSON_ERR;
    /* "%parent~" is both protected and a reference; the public guards block
     * it, so this sanctioned path writes it directly. */
    return set_internal(o, "%parent~", pathid);
}

int
ejson_serialize(ejson *o, char *buf, size_t len, size_t *out_len)
{
    const jsmntok_t *t;
    int pos, i, tok_pos;

    if (!o)
        return EJSON_ERR;

    if (!o->dirty && o->data && o->json_len > 0) {
        /* fast path: no mutations since load/compact */
        if (o->json_len >= len)
            return EJSON_ERR_NOMEM;
        memcpy(buf, o->data, o->json_len);
        buf[o->json_len] = '\0';
        if (out_len)
            *out_len = o->json_len;
        return EJSON_OK;
    }

    if (!o->tokens || o->tokens_used == 0)
        return EJSON_ERR;

    t = o->tokens;
    if (t->type != JSMN_OBJECT)
        return EJSON_ERR;

    pos = 0;
    pos = buf_append(buf, len, pos, "{", 1);

    tok_pos = 1;
    for (i = 0; i < t[0].size; i++) {
        const jsmntok_t *key_tok = &o->tokens[tok_pos];
        const jsmntok_t *val_tok = &o->tokens[tok_pos + 1];
        int klen = key_tok->end - key_tok->start;
        int val_span_n;

        if (i > 0)
            pos = buf_append(buf, len, pos, ",", 1);

        /* emit key -- keys are stored raw, so escape on the way out */
        pos = buf_append(buf, len, pos, "\"", 1);
        pos = buf_append_escaped(buf, len, pos, o->data + key_tok->start, klen);
        pos = buf_append(buf, len, pos, "\":", 2);

        /* emit value */
        val_span_n = token_span(val_tok, o->tokens_used - tok_pos - 1);
        if (val_tok->type == JSMN_STRING) {
            /* token bytes are already escaped; emit them verbatim rather
             * than re-escaping (which would grow escapes on every save). */
            int slen = val_tok->end - val_tok->start;

            pos = buf_append(buf, len, pos, "\"", 1);
            pos = buf_append(buf, len, pos, o->data + val_tok->start, slen);
            pos = buf_append(buf, len, pos, "\"", 1);
        } else {
            /* primitive, object, or array -- emit raw bytes. jsmn sets a
             * container token's end past its closing brace, so val_tok->end
             * spans the whole value including any nested terminators. */
            int vlen = val_tok->end - val_tok->start;

            pos = buf_append(buf, len, pos, o->data + val_tok->start, vlen);
        }

        tok_pos += 1 + val_span_n;
    }

    pos = buf_append(buf, len, pos, "}", 1);

    if (pos < 0 || (size_t)pos >= len)
        return EJSON_ERR_NOMEM;
    buf[pos] = '\0';
    if (out_len)
        *out_len = (size_t)pos;
    return EJSON_OK;
}

int
ejson_compact(ejson *o)
{
    char *new_data;
    size_t new_alloc;
    size_t new_len;
    int result;

    if (!o)
        return EJSON_ERR;
    if (!o->dirty)
        return EJSON_OK;

    new_alloc = o->data_used + 128;

    for (;;) {
        new_data = malloc(new_alloc);
        if (!new_data)
            return EJSON_ERR_NOMEM;

        result = ejson_serialize(o, new_data, new_alloc, &new_len);
        if (result == EJSON_OK)
            break;
        free(new_data);
        if (result != EJSON_ERR_NOMEM)
            return result;
        new_alloc *= 2;
    }

    /* replace the buffer entirely */
    free(o->data);
    o->json_len = new_len;
    o->data_used = new_len + 1;
    o->data_alloc = new_alloc;
    o->data = new_data;

    result = ejson_parse(o);
    if (result != EJSON_OK)
        return result;

    o->dirty = false;
    return EJSON_OK;
}

/****************************************************************
 * Property iteration
 ****************************************************************/

struct ejson_iter {
    ejson *obj;
    int pair_idx;       /* 0..root.size-1 */
    int token_pos;      /* token index of the current key */
};

ejson_iter *
ejson_iter_begin(ejson *o)
{
    ejson_iter *it;

    if (!o)
        return NULL;
    it = calloc(1, sizeof(*it));
    if (!it)
        return NULL;
    it->obj = o;
    it->pair_idx = 0;
    it->token_pos = 1;
    return it;
}

int
ejson_iter_next(ejson_iter *it, const char **key, const char **value)
{
    ejson *o = it->obj;
    const jsmntok_t *t;
    jsmntok_t *val_tok;
    int val_span_n;

    if (!o->tokens || o->tokens_used == 0)
        return 0;
    t = o->tokens;
    if (t->type != JSMN_OBJECT)
        return 0;

    while (it->pair_idx < t[0].size) {
        int key_idx = it->token_pos;
        int val_idx = it->token_pos + 1;

        val_tok = &o->tokens[val_idx];
        val_span_n = token_span(val_tok, o->tokens_used - it->token_pos - 1);
        it->token_pos += 1 + val_span_n;
        it->pair_idx++;

        *key = token_cstr(o, key_idx);
        if (!*key)
            continue; /* skip a corrupt non-string key */

        *value = token_cstr(o, val_idx);
        if (!*value)
            continue; /* skip a non-scalar (object/array) value */
        return 1;
    }

    return 0;
}

void
ejson_iter_end(ejson_iter *it)
{
    free(it);
}

/****************************************************************
 * Prototype store and inheritance-aware resolve
 ****************************************************************/

struct ejson_store {
    struct {
        char *id;
        ejson *obj;
    } *ent;
    unsigned used;
    unsigned alloc;
};

ejson_store *
ejson_store_new(void)
{
    return calloc(1, sizeof(ejson_store));
}

void
ejson_store_free(ejson_store *s)
{
    unsigned i;

    if (!s)
        return;
    for (i = 0; i < s->used; i++)
        free(s->ent[i].id);
    free(s->ent);
    free(s);
}

int
ejson_store_put(ejson_store *s, const char *id, ejson *o)
{
    unsigned i;
    char *dup;

    if (!s || !id || !o)
        return EJSON_ERR;

    for (i = 0; i < s->used; i++) {
        if (strcmp(s->ent[i].id, id) == 0) {
            s->ent[i].obj = o; /* repoint */
            return EJSON_OK;
        }
    }

    if (s->used == s->alloc) {
        unsigned na = s->alloc ? s->alloc * 2 : 8;
        void *ne = realloc(s->ent, na * sizeof(*s->ent));
        if (!ne)
            return EJSON_ERR_NOMEM;
        s->ent = ne;
        s->alloc = na;
    }

    dup = strdup(id);
    if (!dup)
        return EJSON_ERR_NOMEM;
    s->ent[s->used].id = dup;
    s->ent[s->used].obj = o;
    s->used++;
    return EJSON_OK;
}

ejson *
ejson_store_get(ejson_store *s, const char *id)
{
    unsigned i;

    if (!s || !id)
        return NULL;
    for (i = 0; i < s->used; i++) {
        if (strcmp(s->ent[i].id, id) == 0)
            return s->ent[i].obj;
    }
    return NULL;
}

/* bounded so a cycle in the %parent~ chain cannot loop forever */
#define EJSON_PROTO_MAX_DEPTH 64

static const char *
resolve_rec(ejson_store *s, ejson *o, const char *name, int depth)
{
    const char *v, *pid;
    ejson *parent;

    if (!o || depth > EJSON_PROTO_MAX_DEPTH)
        return NULL;

    /* a local value shadows anything inherited */
    v = ejson_get(o, name);
    if (v)
        return v;

    /* a tombstone stops the walk: the key was deleted here on purpose */
    if (ejson_is_tombstoned(o, name))
        return NULL;

    /* otherwise climb to the prototype parent, if any */
    pid = ejson_get(o, "%parent~");
    if (!pid)
        return NULL;
    parent = ejson_store_get(s, pid);
    if (!parent)
        return NULL;
    return resolve_rec(s, parent, name, depth + 1);
}

const char *
ejson_resolve(ejson_store *s, ejson *o, const char *name)
{
    if (!s || !o || !name)
        return NULL;
    return resolve_rec(s, o, name, 0);
}
