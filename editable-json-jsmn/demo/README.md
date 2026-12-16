# ejson: An Editable JSON Model on jsmn

`ejson` is a small C library that turns [jsmn](https://github.com/zserge/jsmn)'s
parse-only token array into a mutable JSON object model. It builds no tree and
does no per-node allocation. The token array *is* the document; a single
append-only byte arena holds every edit; serialization walks the tokens back
out. On top of that core sits a policy layer encoded in key names: protected
keys, deletion tombstones, references between objects, and prototype-chain
inheritance.

This is a self-contained reimplementation written to accompany the article
"Editable JSON in Place". The companion `jsmn.h` is the stock, unmodified
single-header parser (MIT licensed; its notice is kept in the file).

## Files

| File | Role |
|------|------|
| `jsmn.h` | Vendored stock jsmn tokenizer (unmodified, MIT). |
| `ejson.h` | Public API. |
| `ejson.c` | The model: arena, in-place token edits, serialize/compact, policy layer, prototype store and resolver. |
| `selftest.c` | Assertion-based tests of the awkward cases. |
| `main.c` | A short narrated walk-through, meant to be read as terminal output. |
| `Makefile` | Build, test, and run targets. |

## Prerequisites

- A C99 compiler (`cc`, `gcc`, or `clang`) and `make`.
- Nothing else. There are no external dependencies; `jsmn.h` is header-only and
  is compiled into `ejson.o` via `JSMN_STATIC`.

## Build and Run

```sh
cd demo

make            # builds ejson-demo and ejson-test
make check      # runs the self-test assertions; prints "all tests passed"
make run        # runs the narrated walk-through (main.c)
make clean      # removes the binaries and object file
```

To build with the library's diagnostic logging turned on:

```sh
make CPPFLAGS=-DEJSON_DEBUG
```

Expected `make check` output is one `ok` line per test group followed by
`all tests passed`. Expected `make run` output shows a record edited in place,
then a two-level prototype chain being resolved.

## API at a Glance

```c
ejson *ejson_new(void);                       /* empty {} */
ejson *ejson_new_from_json(const char *json); /* parse; root must be an object */
void   ejson_free(ejson *o);

const char *ejson_get(ejson *o, const char *name);  /* dotted paths: "a.b.c" */
int   ejson_set(ejson *o, const char *name, const char *value);
int   ejson_set_int(ejson *o, const char *name, long value);
int   ejson_delete(ejson *o, const char *name);

int         ejson_set_ref(ejson *o, const char *name, const char *pathid);
const char *ejson_get_ref(ejson *o, const char *name);
int         ejson_delete_ref(ejson *o, const char *name);

int   ejson_set_parent(ejson *o, const char *pathid);   /* writes "%parent~" */
int   ejson_is_tombstoned(ejson *o, const char *name);

int   ejson_serialize(ejson *o, char *buf, size_t len, size_t *out_len);
int   ejson_compact(ejson *o);     /* fold edits into clean bytes, re-parse */

/* prototype store: resolve inherited values along the %parent~ chain */
ejson_store *ejson_store_new(void);
int          ejson_store_put(ejson_store *s, const char *id, ejson *o);
const char  *ejson_resolve(ejson_store *s, ejson *o, const char *name);
```

### Reads are borrowed

A pointer returned by `ejson_get`, `ejson_get_ref`, or `ejson_resolve` is valid
only until the next mutation of the object it came from, or until
`ejson_free`. Copy it if you need it to outlive an edit.

### Values written are strings

Any value you `set` is stored as a JSON string. A number loaded and never
touched survives as a primitive, but writing to it turns it into a quoted
string. This matches the record-store workload the design came from and is
discussed in the article.

## Verifying Memory Safety

The self-test is clean under AddressSanitizer and UndefinedBehaviorSanitizer:

```sh
cc -std=c99 -g -O1 -fsanitize=address,undefined selftest.c ejson.c -o ejson-test-asan
./ejson-test-asan
```
