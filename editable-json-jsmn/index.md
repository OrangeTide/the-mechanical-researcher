---
title: "Editable JSON in Place: Mutating a Parse-Only Tokenizer"
date: 2026-12-16
abstract: "jsmn parses JSON into a flat array of tokens that only point into the source text. A shipping codebase turned that read-only output into a mutable object model without a tree, a hash map, or per-node allocation: the token array becomes the document, a single append-only byte arena holds every edit, and serialization walks the tokens back out. On top of that core sits a policy layer encoded entirely in key names: protected keys, deletion tombstones, reference keys, and prototype-chain inheritance. This is a walk through the whole design, a self-contained C reimplementation you can run, the hardening that parsing untrusted JSON forces, and an honest comparison with the parse-mutate-reserialize round-trip it replaces."
category: c
license: CC0-1.0
---

## Introduction

[jsmn](https://github.com/zserge/jsmn) is a JSON parser that fits in one
header and allocates nothing. It does not build a tree. It does not copy any
strings. It fills a flat array of tokens, where each token records a type and a
pair of offsets into the original text, and then it hands that array back to
you. For reading a small configuration blob or a network message, that is often
everything you need.

The trouble starts when you need to *change* the JSON and write it back. jsmn
has no opinion about mutation, because its tokens are windows onto an immutable
input string. The obvious routes both hurt:

- **Parse into your own structs, mutate those, re-serialize the whole
  document.** You pay for a parallel data model, you copy every string twice,
  and a change to one field rewrites every byte.
- **Patch the text directly.** Now every edit is a string splice with its own
  bounds bugs, and a single changed value shifts the offsets of everything that
  follows.

This article dissects a third approach, taken from a real codebase that stores
many small JSON records and edits them constantly: *keep jsmn's token array and
make it the live, mutable representation of the document.* No tree is ever
built. Values are edited by appending bytes to a single growable arena and
repointing a token at the new bytes. Insertions and deletions shift tokens with
`memmove`. Serialization walks the token array and emits the spans it points
at. The document is never re-parsed until you explicitly compact it.

On top of that mechanical core, the same codebase layers a surprising amount of
semantics without adding a single field to the token struct. Everything, access
control, deletion markers, references between objects, and even prototype-style
inheritance, is encoded in the *names* of keys. We will build the whole thing,
core and policy, as a self-contained library you can compile and run, then look
hard at what it costs and what it buys.

The origin codebase is left unnamed and its application-specific identifiers are
renamed here; the design is what matters, not the product.

## The Parse-Only Starting Point

A jsmn token is deliberately tiny:

```c
typedef struct jsmntok {
    jsmntype_t type;   /* OBJECT, ARRAY, STRING, or PRIMITIVE */
    int start;         /* offset of first byte in the source */
    int end;           /* offset one past the last byte */
    int size;          /* child count: pairs for objects, elems for arrays */
} jsmntok_t;
```

There are no pointers between tokens. The structure of the document is implied
entirely by order and by `size`. Parsing `{"name":"ada","n":41}` yields four
tokens laid out depth-first:

| idx | type      | span          | size | meaning              |
|-----|-----------|---------------|------|----------------------|
| 0   | OBJECT    | `{...}`       | 2    | root, two pairs      |
| 1   | STRING    | `name`        | 1    | key (one value)      |
| 2   | STRING    | `ada`         | 0    | value                |
| 3   | STRING    | `n`           | 1    | key                  |
| 4   | PRIMITIVE | `41`          | 0    | value                |

To find a property you scan the root's children, comparing each key token's
span against the name you want. To skip over a value you have to know how many
tokens it occupies, which for a nested object or array means counting its
children recursively. That recursive count is the one primitive the whole
mutable model leans on:

```c
static int
token_span(const jsmntok_t *t, unsigned count)
{
    int i, j;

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
```

`token_span` answers "how many array slots does the value starting here
occupy, including all of its descendants?" Every structural edit, finding the
next sibling, deleting a value, replacing one, is expressed in terms of it. The
`count` argument is a remaining-tokens budget; we will come back to why it
exists when we get to hardening.

## Treating the Token Array as the Document

The model wraps the token array in a handle that also owns the bytes those
tokens point into:

```c
struct ejson {
    bool dirty;

    unsigned json_len;      /* length of original/compacted JSON */
    unsigned data_used;     /* total bytes consumed in data */
    unsigned data_alloc;    /* allocated size of data */
    char *data;             /* original JSON, then appended strings */

    unsigned tokens_alloc;
    unsigned tokens_used;
    jsmntok_t *tokens;

    char **read_cache;      /* unescaped value per token index */
    unsigned read_cache_len;
};
```

The key design decision lives in that one comment on `data`: the byte buffer
holds **the original JSON followed by any strings appended during edits**. It
is an append-only arena. Nothing in the original region is ever overwritten or
moved while the object is live. When you change a value, the new bytes go on the
end and the token is repointed; the old bytes stay where they are, now dead,
until the next compaction reclaims them.

<figure>
<svg viewBox="0 0 720 300" xmlns="http://www.w3.org/2000/svg" style="width:100%;height:auto;font-family:'IBM Plex Mono',monospace">
  <rect width="720" height="300" fill="#fffef7"/>
  <text x="12" y="24" font-size="13" fill="#6b5b4a">data arena (append-only)</text>
  <!-- original region -->
  <rect x="12" y="34" width="300" height="40" fill="#f0e8d8" stroke="#d4c9b8"/>
  <text x="18" y="59" font-size="13" fill="#2c2420">{"name":"ada","n":41}</text>
  <!-- appended region -->
  <rect x="312" y="34" width="120" height="40" fill="#ecdfc4" stroke="#d4c9b8"/>
  <text x="318" y="59" font-size="13" fill="#8b7355">42</text>
  <rect x="432" y="34" width="276" height="40" fill="#fffef7" stroke="#d4c9b8" stroke-dasharray="3 3"/>
  <text x="438" y="59" font-size="12" fill="#8b7a68">free</text>
  <text x="12" y="92" font-size="11" fill="#8b7a68">offset 0</text>
  <text x="300" y="92" font-size="11" fill="#8b7a68">json_len=21</text>
  <text x="300" y="106" font-size="11" fill="#8b7a68">appended after a set("n","42")</text>

  <!-- token array -->
  <text x="12" y="150" font-size="13" fill="#6b5b4a">token array</text>
  <g font-size="12">
    <rect x="12" y="160" width="110" height="44" fill="#f7efdd" stroke="#d4c9b8"/>
    <text x="22" y="178" fill="#2c2420">OBJECT</text><text x="22" y="196" fill="#8b7a68">size 2</text>
    <rect x="128" y="160" width="130" height="44" fill="#f7efdd" stroke="#d4c9b8"/>
    <text x="138" y="178" fill="#2c2420">STRING "name"</text><text x="138" y="196" fill="#8b7a68">1..5</text>
    <rect x="264" y="160" width="130" height="44" fill="#f7efdd" stroke="#d4c9b8"/>
    <text x="274" y="178" fill="#2c2420">STRING "ada"</text><text x="274" y="196" fill="#8b7a68">8..11</text>
    <rect x="400" y="160" width="110" height="44" fill="#f7efdd" stroke="#d4c9b8"/>
    <text x="410" y="178" fill="#2c2420">STRING "n"</text><text x="410" y="196" fill="#8b7a68">14..15</text>
    <rect x="516" y="160" width="150" height="44" fill="#ecdfc4" stroke="#8b7355"/>
    <text x="526" y="178" fill="#1a1512">STRING "42"</text><text x="526" y="196" fill="#8b7355">start/end repointed</text>
  </g>
  <!-- arrows -->
  <defs><marker id="ah" markerWidth="8" markerHeight="8" refX="6" refY="3" orient="auto"><path d="M0,0 L6,3 L0,6 Z" fill="#8b7355"/></marker></defs>
  <path d="M591 160 C 591 120, 372 110, 372 74" fill="none" stroke="#8b7355" stroke-width="1.5" marker-end="url(#ah)"/>
  <text x="300" y="240" font-size="12" fill="#8b7a68">The value token for "n" now points into the appended region.</text>
  <text x="300" y="258" font-size="12" fill="#8b7a68">The original "41" bytes are still present but unreferenced (dead).</text>
</svg>
<figcaption>After <code>set("n","42")</code>: the new value is appended and the token is
repointed. Nothing in the original region moves.</figcaption>
</figure>

Two independent growable regions, then: the byte arena and the token array. The
tokens are the structure; the arena is the content. A value edit touches the
arena and one token. A key insert or delete touches only the token array. This
split is the whole trick.

## Reading a Value

jsmn leaves escape sequences in place: a token for `"she said \"hi\""` spans the
bytes with the backslashes still in them. Callers want the decoded string, so
reads unescape on demand. To keep repeat reads cheap and to keep the arena in
its canonical escaped form, each decoded value is cached by token index:

```c
static char *
token_cstr(ejson *o, int idx)
{
    jsmntok_t *t = &o->tokens[idx];
    ...
    if (o->read_cache[idx])
        return o->read_cache[idx];
    s = json_token_unescape_alloc(o->data, t);   /* decode once */
    o->read_cache[idx] = s;
    return s;
}
```

The cache is keyed by token index, so any mutation that shifts indices (every
insert or delete) throws the whole cache away. That is a deliberate trade: reads
between edits are free after the first, and correctness after an edit is
guaranteed by the simplest possible invalidation.

Lookups accept dotted paths. An exact top-level match is tried first, which
lets a flat key that literally contains a dot still work, and otherwise the name
is split on `.` and walked object by object:

```c
const char *v = ejson_get(o, "a.b.c");   /* nested */
const char *w = ejson_get(o, "n");        /* flat */
```

## Writing a Value

A write is where the arena earns its keep. The new value is JSON-escaped and
appended, then one of two things happens.

If the key already exists, the value token is repointed in place. If the old
value was a nested object or array, its now-orphaned child tokens are spliced
out with a `memmove` so the array stays dense:

```c
key_idx = find_prop(o, name);
if (key_idx >= 0) {
    jsmntok_t *val_tok = &o->tokens[key_idx + 1];
    int old_span = token_span(val_tok, o->tokens_used - key_idx - 1);

    if (old_span > 1) {
        int remove_count = old_span - 1;
        int src = key_idx + 1 + old_span;
        int remaining = o->tokens_used - src;
        memmove(&o->tokens[key_idx + 2], &o->tokens[src],
            sizeof(jsmntok_t) * remaining);
        o->tokens_used -= remove_count;
    }

    val_tok = &o->tokens[key_idx + 1];   /* re-seat after the move */
    val_tok->type = JSMN_STRING;
    val_tok->start = val_off;            /* into the appended region */
    val_tok->end = val_off + esc_len;
    val_tok->size = 0;
}
```

If the key is new, a key token and a value token are appended after the last
existing pair, growing the array if needed, and the root's `size` is bumped.

Note the `val_tok->type = JSMN_STRING` on every write. **This model stores every
written value as a JSON string.** A number that is loaded and never touched
survives as a primitive, because its original bytes are emitted verbatim. But
the moment you write to it, `41` becomes `"42"`. This is visible in the demo
output below, where `hp` starts as the number `12` and becomes the string `"9"`
after an edit. For the record store this design came from, where values are
read back as C strings anyway, that is a non-issue. For a document where the
distinction between `42` and `"42"` is load-bearing, it is a real limitation,
and we list it plainly at the end.

## Deleting, and the memmove Dance

Deletion is the mirror image: find the key, measure the key-plus-value span
with `token_span`, and close the gap with a single `memmove`:

```c
val_span = token_span(&o->tokens[key_idx + 1], o->tokens_used - key_idx - 1);
total = 1 + val_span;                 /* key token + value token(s) */
remaining = o->tokens_used - key_idx - total;
if (remaining > 0)
    memmove(&o->tokens[key_idx], &o->tokens[key_idx + total],
        sizeof(jsmntok_t) * remaining);
o->tokens_used -= total;
o->tokens[0].size -= 1;
```

<figure>
<svg viewBox="0 0 720 210" xmlns="http://www.w3.org/2000/svg" style="width:100%;height:auto;font-family:'IBM Plex Mono',monospace">
  <rect width="720" height="210" fill="#fffef7"/>
  <text x="12" y="22" font-size="12" fill="#6b5b4a">before delete("name")</text>
  <g font-size="11">
    <rect x="12" y="32" width="90" height="34" fill="#f7efdd" stroke="#d4c9b8"/><text x="20" y="53" fill="#2c2420">OBJECT</text>
    <rect x="104" y="32" width="120" height="34" fill="#ecdfc4" stroke="#8b7355"/><text x="112" y="53" fill="#1a1512">"name" key</text>
    <rect x="226" y="32" width="120" height="34" fill="#ecdfc4" stroke="#8b7355"/><text x="234" y="53" fill="#1a1512">"ada" value</text>
    <rect x="348" y="32" width="90" height="34" fill="#f7efdd" stroke="#d4c9b8"/><text x="356" y="53" fill="#2c2420">"n" key</text>
    <rect x="440" y="32" width="90" height="34" fill="#f7efdd" stroke="#d4c9b8"/><text x="448" y="53" fill="#2c2420">41 value</text>
  </g>
  <text x="104" y="86" font-size="11" fill="#8b7355">span to remove (2 tokens)</text>

  <defs><marker id="ad" markerWidth="8" markerHeight="8" refX="6" refY="3" orient="auto"><path d="M0,0 L6,3 L0,6 Z" fill="#5a8a5a"/></marker></defs>
  <path d="M400 92 L400 112" stroke="#5a8a5a" stroke-width="1.5" marker-end="url(#ad)"/>
  <text x="300" y="108" font-size="11" fill="#5a8a5a">memmove tail left over the gap</text>

  <text x="12" y="150" font-size="12" fill="#6b5b4a">after</text>
  <g font-size="11">
    <rect x="12" y="160" width="90" height="34" fill="#f7efdd" stroke="#d4c9b8"/><text x="20" y="181" fill="#2c2420">OBJECT</text>
    <rect x="104" y="160" width="90" height="34" fill="#f7efdd" stroke="#d4c9b8"/><text x="112" y="181" fill="#2c2420">"n" key</text>
    <rect x="196" y="160" width="90" height="34" fill="#f7efdd" stroke="#d4c9b8"/><text x="204" y="181" fill="#2c2420">41 value</text>
    <rect x="288" y="160" width="120" height="34" fill="#fffef7" stroke="#d4c9b8" stroke-dasharray="3 3"/><text x="296" y="181" fill="#8b7a68">freed slots</text>
  </g>
</svg>
<figcaption>Deletion measures the key-and-value span, then slides the trailing
tokens left with one <code>memmove</code>. The arena is untouched.</figcaption>
</figure>

Both operations are O(tokens-after-the-edit) in the array and allocation-free
in the common case. The arena only grows; it never shuffles while the object is
live.

## Serializing and Compacting

Writing the document back out is a walk of the token array. For each pair, emit
the key (escaping it, because keys are stored raw), then the value. A string
value's bytes are already escaped in the arena, so they are emitted
**verbatim**; re-escaping them here would double the backslashes on every save
cycle. A primitive, object, or array value is emitted as its raw span, which for
a container includes everything up to its closing brace:

```c
if (val_tok->type == JSMN_STRING) {
    int slen = val_tok->end - val_tok->start;
    pos = buf_append(buf, len, pos, "\"", 1);
    pos = buf_append(buf, len, pos, o->data + val_tok->start, slen);
    pos = buf_append(buf, len, pos, "\"", 1);
} else {
    int vlen = val_tok->end - val_tok->start;
    pos = buf_append(buf, len, pos, o->data + val_tok->start, vlen);
}
```

There is a fast path: an object with no edits since it was loaded serializes by
copying its original bytes straight out, no token walk at all. Only a `dirty`
object pays for the walk.

Dead bytes accumulate in the arena as values are overwritten. `ejson_compact`
is the garbage collector: it serializes into a fresh buffer, swaps it in, and
re-parses. After a compaction the arena is exactly the live document again and
the `dirty` flag resets. The strategy is to edit freely and compact at a natural
boundary, when the record is about to be persisted, not after every field.

## The Policy Layer: Semantics in the Key Name

Here the design turns from mechanism to policy, and the move is unusual: none of
it changes the token struct or the arena. Every higher-level rule is encoded in
the *name* of a key, distinguished by a marker character.

```c
#define EJSON_PROTECT_MARK  '%'   /* leading: reserved, internal-only key */
#define EJSON_TOMB_MARK     '!'   /* leading: tombstone for the key after it */
#define EJSON_REF_MARK      '~'   /* trailing: value is a path-id reference */
```

- **Protected keys** begin with `%`. The public `ejson_set` and `ejson_delete`
  refuse any name that starts with a marker, so application code can never write
  `%parent` or a raw `!tombstone` directly. Internal code reaches them through
  narrow, validated entry points.
- **Reference keys** end with `~`. Their value is not free text but a *path-id*
  pointing at another object. `ejson_set_ref("owner", "players/ada")` stores the
  pair under the key `owner~`, and the value is validated: non-empty, bounded
  length, no control characters, whitespace, quotes, or backslashes.
- **Tombstones** begin with `!`. They are how deletion interacts with
  inheritance, which is the next section.

The guard that enforces this is small and total:

```c
int
ejson_set(ejson *o, const char *name, const char *value)
{
    if (name[0] == EJSON_PROTECT_MARK) return EJSON_ERR_PROTECTED;
    if (name[0] == EJSON_TOMB_MARK)    return EJSON_ERR_PROTECTED;
    if (ejson_is_ref(name))            return EJSON_ERR_PROTECTED;
    ...
}
```

Encoding policy in names rather than in a richer node type keeps the token
struct at four `int`s and lets the entire JSON toolchain, including external
tools that have never heard of these rules, still parse and pretty-print the
records. The cost is that the namespace now has reserved regions, and a bug that
lets a marker through the guard is a policy breach, not just a bad value. We
treat exactly that case in the hardening section.

## Prototype Chains and Tombstones

The records this came from support prototype-style inheritance: an object can
name a `%parent`, and a property it does not define locally is inherited from
that parent, which may itself have a parent. A goblin instance inherits from a
goblin prototype, which inherits from a generic creature.

Inheritance creates a deletion problem. If an instance inherits `sound` from its
prototype and you "delete" `sound` on the instance, a plain delete does nothing
visible, the value simply reappears from the parent on the next lookup. The
fix is a **tombstone**: deleting an inherited key writes a marker that stops the
chain walk. The delete path knows whether a tombstone is even needed:

```c
static int
delete_core(ejson *o, const char *name)
{
    /* No parent? Nothing is inherited, so a plain delete suffices. */
    if (find_prop(o, "%parent~") < 0 && find_prop(o, "%parent") < 0)
        return delete_internal(o, name);

    /* Has a parent: hard-delete the local value AND drop a tombstone. */
    delete_internal(o, name);
    tomb = tombstone_name(name, stack_buf, sizeof(stack_buf));  /* "!name" */
    return set_internal(o, tomb, "1");
}
```

Setting a value again clears its tombstone, so the shadow is lifted. The
resolver ties it together: a local value wins; a tombstone stops the search; an
absent key climbs to the parent named by `%parent~`, looked up in a small object
store. A depth bound makes a cyclic parent chain terminate instead of looping:

```c
static const char *
resolve_rec(ejson_store *s, ejson *o, const char *name, int depth)
{
    const char *v, *pid;

    if (!o || depth > EJSON_PROTO_MAX_DEPTH)
        return NULL;
    v = ejson_get(o, name);              /* local value shadows parent */
    if (v)
        return v;
    if (ejson_is_tombstoned(o, name))    /* deleted here on purpose */
        return NULL;
    pid = ejson_get(o, "%parent~");      /* climb */
    if (!pid)
        return NULL;
    return resolve_rec(s, ejson_store_get(s, pid), name, depth + 1);
}
```

The store here is a flat registry mapping a path-id to a live object. In the
origin system that lookup is a whole identity module; the demo keeps it to a
linear table so the inheritance logic is the thing on display.

## Hardening: Parsing Untrusted JSON

A record store reads JSON that may have come from disk corruption, an older
format version, or a hostile client. jsmn itself is careful, but the mutable
layer walks and edits the token array on the assumption that it describes a
well-formed object, and that assumption is exactly where a crafted input would
attack. The defenses are specific and worth enumerating, because each one maps
to a concrete thing that goes wrong without it.

**The root must be a JSON object.** Every mutation path indexes `tokens[0]` as an
object and walks its children by `size`. A top-level array, string, or number,
or an empty token array, would send `find_prop` and the serializer off the end.
The parse wrapper rejects anything whose first token is not an object:

```c
if (r == 0 || tokens[0].type != JSMN_OBJECT) {
    LOG_ERR("root is not a JSON object");
    goto fail;
}
```

**The token count is capped.** A deeply nested or enormous input could ask for an
unbounded token array. Parsing grows the array geometrically but stops at a
ceiling (`EJSON_MAX_TOKENS`), turning a resource-exhaustion input into a clean
parse failure.

**`token_span` carries a remaining-tokens budget.** This is the subtle one. The
recursion trusts each container's `size` field to count its children. A
malformed or adversarial tree, for instance one where a `size` claims more
children than the array actually holds, could drive the recursion to read past
the end of the token array. The `count` argument bounds it: when the budget is
exhausted, the recursion returns instead of dereferencing a token that is not
there.

```c
if ((int)count <= 0)
    return 0;
```

**Reference values are validated, not trusted.** A `~` key's value becomes a
path-id handed to the identity layer. `ref_value_valid` rejects empty values,
over-long values, control characters, whitespace, quotes, and backslashes
before the value is ever stored, so a reference can never smuggle a quote that
would break out of its JSON string or a control byte into a path.

**Markers cannot be written through the front door.** Because `%`, `!`, and `~`
carry meaning, letting application input set a key like `%parent~` or `!hp`
directly would be a privilege escalation: a client could forge an inheritance
link or tombstone a field it should not control. The public API refuses every
marker-prefixed and reference-suffixed name, and the few legitimate writers of
those keys go through separate, validated functions.

**Escaping is handled at both boundaries and never doubled.** Values are escaped
once on the way into the arena and emitted verbatim on the way out; keys are
stored raw and escaped only on output. The invariant, escaped-in-arena for
values, raw-in-arena for keys, is what keeps a save-load-save cycle from growing
backslashes without bound, and it is the kind of thing a round-trip test must
pin down. The demo's self-test does exactly that: it saves, compacts, saves
again, and asserts the bytes are identical.

None of these guards is clever. They are the price of letting a parser's output
double as a mutable structure: every place the code trusts jsmn's `size` and
offsets, an attacker who can shape the input gets a vote, and each guard takes
that vote away.

## In-Place Arena Versus Text Round-Trip

The design this article dissects exists to replace the most common alternative:
parse the JSON, mutate a model, and re-serialize the entire document on every
change. It is worth being concrete about when the arena model wins and when the
round-trip is simply the better engineering choice.

| Dimension | In-place token arena | Parse, mutate struct, re-serialize |
|-----------|----------------------|-------------------------------------|
| Allocations per edit | Zero in the common case (arena has slack); amortized on growth | Whole-document serialize buffer, often a fresh parse too |
| Cost of one field change | O(tokens after the edit) for a move, plus the appended bytes | O(whole document): re-render every byte |
| Reads between edits | Cached, pointer-returning after first decode | Depends on model; often already native values |
| Memory shape | Two flat arrays; no per-node heap nodes | Tree or map with a heap node per value |
| Dead space | Accumulates until `compact` | None; rebuilt each time |
| Number vs string fidelity | Lost on any written value (becomes a string) | Preserved by the model's types |
| Nested mutation | Only whole-value replace; no deep edit without re-parse | Natural, the model is a real tree |
| External tool compatibility | Perfect: output is ordinary JSON | Perfect |
| Conceptual weight | High: offsets, spans, manual `memmove` | Low: idiomatic structs |

The arena model is the right tool under a specific load: **many small records,
each edited field-by-field many times, read far more often than their structure
changes, where values are consumed as strings.** That is a game object store, a
settings database, a session cache. Under that load it avoids a parse and a
full re-render on every touch and keeps allocation near zero.

It is the wrong tool when the document is large and edits are deep, when numeric
and boolean types must survive a write, or when the team's time is worth more
than the saved allocations. The round-trip is less code, has fewer places to
get an offset wrong, and preserves types for free. The honest summary is that
this is a performance specialization bought with a real increase in conceptual
surface area, and it pays off only where that surface is exercised hard.

## Running the Demo

The demo is a self-contained C library (`ejson.c`, `ejson.h`) over a vendored,
unmodified `jsmn.h`, plus a self-test and a short narrated program. Build and
run it:

```sh
cd demo
make            # builds ejson-demo and ejson-test
make check      # runs the assertions
make run        # runs the narrated walk-through
```

The self-test covers the awkward cases: a scalar replacing a nested value, the
escaped-storage round-trip, prototype resolution with shadowing and tombstones,
and a cyclic parent chain that must terminate.

<div style="margin:1.5rem 0">
<svg xmlns="http://www.w3.org/2000/svg" width="720" height="320" style="width:100%;height:auto">
  <style>
    text { font-family: ui-monospace, 'SF Mono', 'Cascadia Code', Menlo, Consolas, monospace; font-size: 13px; white-space: pre; }
    .bg { fill: #1e1e2e; }
    .titlebar { fill: #313244; }
    .title { fill: #cdd6f4; }
    .t { fill: #cdd6f4; }
  </style>
  <rect class="bg" width="720" height="320" rx="8"/>
  <rect class="titlebar" width="720" height="32" rx="8"/>
  <rect class="bg" x="0" y="24" width="720" height="8"/>
  <circle cx="20" cy="16" r="6" fill="#f38ba8"/>
  <circle cx="40" cy="16" r="6" fill="#f9e2af"/>
  <circle cx="60" cy="16" r="6" fill="#a6e3a1"/>
  <text class="title" x="80" y="20">ejson demo</text>
  <text y="56" x="16"><tspan class="t">== editing in place ==</tspan></text>
  <text y="78" x="16"><tspan class="t">  loaded:            {"name":"goblin","hp":12,"gold":3}</tspan></text>
  <text y="100" x="16"><tspan class="t">  after edits:       {"name":"goblin","hp":"9","state":"angry"}</tspan></text>
  <text y="122" x="16"><tspan class="t">  hp reads back:     9</tspan></text>
  <text y="144" x="16"><tspan class="t">  after compact:     {"name":"goblin","hp":"9","state":"angry"}</tspan></text>
  <text y="166" x="16"></text>
  <text y="188" x="16"><tspan class="t">== prototype chain ==</tspan></text>
  <text y="210" x="16"><tspan class="t">  mob/42 -&gt; proto/goblin -&gt; proto/creature</tspan></text>
  <text y="232" x="16"><tspan class="t">  resolve hp:        7 (local)</tspan></text>
  <text y="254" x="16"><tspan class="t">  resolve name:      goblin (parent)</tspan></text>
  <text y="276" x="16"><tspan class="t">  resolve sound:     roar (grandparent)</tspan></text>
  <text y="298" x="16"><tspan class="t">  delete sound, then (nil, tombstoned)</tspan></text>
</svg>
</div>

Note `hp` in the first block: loaded as the number `12`, it reads back and
serializes as the string `"9"` after an edit, the type-fidelity trade-off made
concrete. In the second block, `hp` resolves locally, `name` from the immediate
prototype, `sound` from the grandparent, and after a delete the tombstone hides
the inherited `sound` entirely.

The full build and API notes are in the demo's
[README](demo/README.md) ([HTML](demo/README.html)).

## Limitations and Honest Trade-offs

- **Written values are strings.** Any value you set becomes a JSON string.
  Untouched primitives survive only because their original bytes pass through.
- **No deep edits.** You can replace a whole nested value, but you cannot reach
  into a sub-object and change one of its fields without reading it out,
  editing, and writing it back as a blob. The model is flat on purpose.
- **Dead space until compaction.** Overwriting values grows the arena. A
  long-lived, heavily-edited object must be compacted or it bloats.
- **Index-keyed caches are fragile by nature.** The read cache is correct only
  because every mutation clears it wholesale. A future optimization that tried
  to preserve the cache across edits would have to track index shifts, which is
  exactly the complexity this design avoids.
- **`\uXXXX` escapes pass through undecoded.** Unescaping emits them verbatim
  rather than folding them to their characters, which is fine for round-tripping
  but means a reader does not get the decoded code point.

None of these sank the origin project, because its workload matched the design.
Listing them is the point: this is a sharp tool with a narrow grip, and knowing
where the grip ends is most of knowing when to pick it up.

## Conclusion

jsmn gives you a flat array of tokens that only point into the source text, and
stops there. The design in this article asks what happens if you refuse to build
anything more and instead make that array the document itself: edits append to a
single arena and repoint a token, structure changes slide tokens with
`memmove`, and serialization walks the tokens back out. The result carries real
inheritance semantics, protected keys, references, and tombstones, without ever
growing the four-integer token struct, because all of that lives in the names of
keys.

It is not a general-purpose JSON library and was never meant to be. It is a
performance specialization for a store of many small, string-valued records
edited in place, and it buys its speed with offsets, spans, and a handful of
guards that exist solely because a parser's output is now doing a mutable
structure's job. Under the load it was built for, that is a good trade. Away
from that load, the ordinary parse-mutate-reserialize round-trip is less code
and preserves more, and the most useful thing this design teaches is how to tell
the two situations apart.
