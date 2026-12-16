#include "ejson.h"

#include <stdio.h>

/* A short narrated walk-through, meant to be read as terminal output. It
 * loads a record, edits it in place, shows the serialized result, then builds
 * a two-level prototype chain and resolves inherited values. */

static void
show(ejson *o, const char *label)
{
    char buf[1024];
    size_t n = 0;

    if (ejson_serialize(o, buf, sizeof(buf), &n) == EJSON_OK)
        printf("  %-18s %s\n", label, buf);
    else
        printf("  %-18s <serialize failed>\n", label);
}

int
main(void)
{
    ejson *mob;
    ejson_store *store;
    ejson *creature, *goblin, *inst;

    puts("== editing in place ==");
    mob = ejson_new_from_json("{\"name\":\"goblin\",\"hp\":12,\"gold\":3}");
    show(mob, "loaded:");

    ejson_set_int(mob, "hp", 9);           /* took a hit */
    ejson_set(mob, "state", "angry");      /* new property */
    ejson_delete(mob, "gold");             /* looted */
    show(mob, "after edits:");
    printf("  %-18s %s\n", "hp reads back:", ejson_get(mob, "hp"));

    ejson_compact(mob);                    /* fold edits into clean bytes */
    show(mob, "after compact:");
    ejson_free(mob);

    puts("");
    puts("== prototype chain ==");
    store = ejson_store_new();
    creature = ejson_new_from_json(
        "{\"hp\":\"100\",\"name\":\"creature\",\"sound\":\"roar\"}");
    goblin = ejson_new_from_json("{\"name\":\"goblin\"}");
    inst = ejson_new_from_json("{\"hp\":\"7\"}");

    ejson_store_put(store, "proto/creature", creature);
    ejson_store_put(store, "proto/goblin", goblin);
    ejson_store_put(store, "mob/42", inst);
    ejson_set_parent(goblin, "proto/creature");
    ejson_set_parent(inst, "proto/goblin");

    printf("  mob/42 -> proto/goblin -> proto/creature\n");
    printf("  %-18s %s (local)\n",    "resolve hp:",    ejson_resolve(store, inst, "hp"));
    printf("  %-18s %s (parent)\n",   "resolve name:",  ejson_resolve(store, inst, "name"));
    printf("  %-18s %s (grandparent)\n", "resolve sound:", ejson_resolve(store, inst, "sound"));

    ejson_delete(inst, "sound");           /* shadow the inherited value */
    printf("  %-18s %s\n", "delete sound, then",
        ejson_resolve(store, inst, "sound") ? ejson_resolve(store, inst, "sound") : "(nil, tombstoned)");

    ejson_free(creature);
    ejson_free(goblin);
    ejson_free(inst);
    ejson_store_free(store);
    return 0;
}
