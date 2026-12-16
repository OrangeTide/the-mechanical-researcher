#include "ejson.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* small helper: serialize into a fixed buffer and return it */
static const char *
ser(ejson *o, char *buf, size_t len)
{
    size_t n = 0;
    int rc = ejson_serialize(o, buf, len, &n);
    assert(rc == EJSON_OK);
    assert(n == strlen(buf));
    return buf;
}

static void
test_basic(void)
{
    char buf[512];
    ejson *o = ejson_new_from_json("{\"name\":\"ada\",\"n\":41}");
    assert(o);

    assert(strcmp(ejson_get(o, "name"), "ada") == 0);
    assert(strcmp(ejson_get(o, "n"), "41") == 0);
    assert(ejson_get(o, "missing") == NULL);

    /* fast path: unmodified object serializes to its original bytes */
    assert(!ejson_dirty(o));
    assert(strcmp(ser(o, buf, sizeof(buf)), "{\"name\":\"ada\",\"n\":41}") == 0);

    /* update in place, then add a new key */
    assert(ejson_set(o, "n", "42") == EJSON_OK);
    assert(ejson_dirty(o));
    assert(strcmp(ejson_get(o, "n"), "42") == 0);
    assert(ejson_set(o, "lang", "C") == EJSON_OK);
    assert(strcmp(ser(o, buf, sizeof(buf)),
        "{\"name\":\"ada\",\"n\":\"42\",\"lang\":\"C\"}") == 0);

    ejson_free(o);
    printf("  ok   basic get/set/add\n");
}

static void
test_escaping(void)
{
    char a[512], b[512];
    size_t na = 0, nb = 0;
    ejson *o = ejson_new();
    assert(o);

    /* a value with JSON hazards: read back unescaped, stored escaped */
    assert(ejson_set(o, "msg", "she said \"hi\"\nbye\t.") == EJSON_OK);
    assert(strcmp(ejson_get(o, "msg"), "she said \"hi\"\nbye\t.") == 0);

    assert(ejson_serialize(o, a, sizeof(a), &na) == EJSON_OK);
    assert(strstr(a, "\\\"hi\\\"") != NULL);  /* quotes escaped on the wire */
    assert(strstr(a, "\\n") != NULL);

    /* round-trip must be idempotent: escapes do not grow across save cycles */
    assert(ejson_compact(o) == EJSON_OK);
    assert(ejson_serialize(o, b, sizeof(b), &nb) == EJSON_OK);
    assert(na == nb && strcmp(a, b) == 0);
    assert(strcmp(ejson_get(o, "msg"), "she said \"hi\"\nbye\t.") == 0);

    ejson_free(o);
    printf("  ok   escaped storage round-trips\n");
}

static void
test_nested_read(void)
{
    ejson *o = ejson_new_from_json(
        "{\"a\":{\"b\":{\"c\":\"deep\"}},\"x\":[1,2,3]}");
    assert(o);

    assert(strcmp(ejson_get(o, "a.b.c"), "deep") == 0);
    assert(ejson_get(o, "a.b") == NULL);  /* object value, not a scalar */
    assert(ejson_get(o, "a.z") == NULL);

    ejson_free(o);
    printf("  ok   dotted-path read into nested objects\n");
}

static void
test_replace_complex(void)
{
    char buf[512];
    ejson *o = ejson_new_from_json("{\"k\":{\"deep\":[1,2,3]},\"tail\":9}");
    assert(o);

    /* replacing an object value with a scalar must drop its child tokens and
     * keep the trailing pair intact */
    assert(ejson_set(o, "k", "flat") == EJSON_OK);
    assert(strcmp(ejson_get(o, "k"), "flat") == 0);
    assert(strcmp(ejson_get(o, "tail"), "9") == 0);
    assert(strcmp(ser(o, buf, sizeof(buf)),
        "{\"k\":\"flat\",\"tail\":9}") == 0);

    ejson_free(o);
    printf("  ok   scalar replaces a complex value\n");
}

static void
test_protected(void)
{
    ejson *o = ejson_new();
    assert(o);

    assert(ejson_set(o, "%secret", "x") == EJSON_ERR_PROTECTED);
    assert(ejson_set(o, "!tomb", "x") == EJSON_ERR_PROTECTED);
    assert(ejson_set(o, "ref~", "x") == EJSON_ERR_PROTECTED);
    assert(ejson_delete(o, "%secret") == EJSON_ERR_PROTECTED);

    ejson_free(o);
    printf("  ok   marker names are rejected by the public API\n");
}

static void
test_refs(void)
{
    ejson *o = ejson_new();
    assert(o);

    assert(ejson_set_ref(o, "owner", "players/ada") == EJSON_OK);
    assert(strcmp(ejson_get_ref(o, "owner"), "players/ada") == 0);
    assert(ejson_is_ref("owner~"));
    assert(!ejson_is_ref("owner"));

    /* a bad path-id is refused */
    assert(ejson_set_ref(o, "bad", "has space") == EJSON_ERR);
    assert(ejson_set_ref(o, "bad", "has\"quote") == EJSON_ERR);

    ejson_free(o);
    printf("  ok   reference keys validate the path-id\n");
}

static void
test_tombstone(void)
{
    ejson *o = ejson_new_from_json("{\"hp\":\"10\"}");
    assert(o);

    /* without a parent, delete is plain: no tombstone */
    assert(ejson_delete(o, "hp") == EJSON_OK);
    assert(ejson_get(o, "hp") == NULL);
    assert(!ejson_is_tombstoned(o, "hp"));

    /* with a parent, delete leaves a tombstone */
    assert(ejson_set(o, "hp", "10") == EJSON_OK);
    assert(ejson_set_parent(o, "proto/base") == EJSON_OK);
    assert(ejson_delete(o, "hp") == EJSON_OK);
    assert(ejson_get(o, "hp") == NULL);
    assert(ejson_is_tombstoned(o, "hp"));

    /* setting the value again clears the tombstone */
    assert(ejson_set(o, "hp", "12") == EJSON_OK);
    assert(!ejson_is_tombstoned(o, "hp"));
    assert(strcmp(ejson_get(o, "hp"), "12") == 0);

    ejson_free(o);
    printf("  ok   prototype-aware delete writes/clears a tombstone\n");
}

static void
test_prototype_chain(void)
{
    ejson_store *s = ejson_store_new();
    ejson *base, *mid, *inst;
    assert(s);

    base = ejson_new_from_json("{\"hp\":\"100\",\"name\":\"creature\",\"sound\":\"roar\"}");
    mid  = ejson_new_from_json("{\"name\":\"goblin\"}");
    inst = ejson_new_from_json("{\"hp\":\"7\"}");
    assert(base && mid && inst);

    assert(ejson_store_put(s, "proto/creature", base) == EJSON_OK);
    assert(ejson_store_put(s, "proto/goblin", mid) == EJSON_OK);
    assert(ejson_store_put(s, "mob/42", inst) == EJSON_OK);

    assert(ejson_set_parent(mid, "proto/creature") == EJSON_OK);
    assert(ejson_set_parent(inst, "proto/goblin") == EJSON_OK);

    /* local wins; otherwise climb the chain */
    assert(strcmp(ejson_resolve(s, inst, "hp"), "7") == 0);
    assert(strcmp(ejson_resolve(s, inst, "name"), "goblin") == 0);
    assert(strcmp(ejson_resolve(s, inst, "sound"), "roar") == 0);
    assert(ejson_resolve(s, inst, "missing") == NULL);

    /* a tombstone on the instance hides an inherited value */
    assert(ejson_delete(inst, "sound") == EJSON_OK);
    assert(ejson_is_tombstoned(inst, "sound"));
    assert(ejson_resolve(s, inst, "sound") == NULL);

    ejson_free(base);
    ejson_free(mid);
    ejson_free(inst);
    ejson_store_free(s);
    printf("  ok   prototype chain resolves with shadow and tombstone\n");
}

static void
test_cycle_guard(void)
{
    ejson_store *s = ejson_store_new();
    ejson *a = ejson_new();
    ejson *b = ejson_new();
    assert(s && a && b);

    ejson_store_put(s, "a", a);
    ejson_store_put(s, "b", b);
    ejson_set_parent(a, "b");
    ejson_set_parent(b, "a");  /* cycle */

    /* must terminate and report absence rather than loop */
    assert(ejson_resolve(s, a, "nope") == NULL);

    ejson_free(a);
    ejson_free(b);
    ejson_store_free(s);
    printf("  ok   cyclic prototype chain is bounded\n");
}

static void
test_iteration(void)
{
    ejson *o = ejson_new_from_json(
        "{\"a\":\"1\",\"nested\":{\"x\":1},\"b\":\"2\"}");
    ejson_iter *it;
    const char *k, *v;
    int seen = 0;
    assert(o);

    it = ejson_iter_begin(o);
    assert(it);
    while (ejson_iter_next(it, &k, &v)) {
        /* nested object value is skipped; only scalars are yielded */
        assert(strcmp(k, "nested") != 0);
        seen++;
    }
    ejson_iter_end(it);
    assert(seen == 2);

    ejson_free(o);
    printf("  ok   iteration yields scalar pairs only\n");
}

int
main(void)
{
    printf("ejson self-test\n");
    test_basic();
    test_escaping();
    test_nested_read();
    test_replace_complex();
    test_protected();
    test_refs();
    test_tombstone();
    test_prototype_chain();
    test_cycle_guard();
    test_iteration();
    printf("all tests passed\n");
    return 0;
}
