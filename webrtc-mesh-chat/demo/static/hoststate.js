"use strict";

/* hoststate.js : reference host-authoritative state helper on the transport.
 *
 * One peer in the room is the host and owns the canonical state. Every peer
 * also keeps a replica, kept current by deltas, so any peer can take over if
 * the host leaves. The model:
 *
 *   - Host is the lowest peer id in the room. Ids are monotonic, so that is the
 *     earliest joiner still present, and it needs no election round: each peer
 *     computes it locally from webp2p.peers. When the host leaves, the next
 *     lowest id promotes itself, and it already holds the replica.
 *   - A non-host peer sends an intent ("move goblin3 to 12,7"). Only the host
 *     applies intents. It turns each into one or more deltas, applies them to
 *     its own replica, and broadcasts them. Every peer applies deltas in
 *     arrival order. Conflicts are the host's to resolve, in applyIntent.
 *   - A joiner requests a snapshot from the host as soon as the host's
 *     DataChannel opens, and applies deltas only after the snapshot lands. The
 *     snapshot and later deltas share one DataChannel, so they stay in order.
 *
 * An app supplies the policy and the state shape; the helper supplies the
 * plumbing. Create one per channel:
 *
 *   const store = createHostState({
 *       channel: "map",
 *       initial()               { return { tokens: {} }; },
 *       applyIntent(s, i, from) { ... return delta or [deltas] or null; },
 *       applyDelta(s, d)        { ... mutate s; },
 *       onChange(s, why)        { render(s); },
 *       load()                  { return saved || null; },   // optional
 *       save(s)                 { ... },                      // optional
 *   });
 *   store.intent({ op: "move", id: "goblin3", x: 12, y: 7 });
 *   store.state;   store.isHost;   store.synced;
 *
 * applyIntent runs only on the host. applyDelta runs on every peer, including
 * the host, so state changes take one path. load and save are the persistence
 * seam: a host calls load() for its starting state and save() on every change.
 * Leave them out and state lives only as long as some peer holds it.
 *
 * Pass a transport as the second argument for testing; it defaults to the
 * global webp2p.
 */

function createHostState(opts, transport) {
    const t = transport || webp2p;
    const channel = opts.channel;
    const applyIntent = opts.applyIntent;
    const applyDelta = opts.applyDelta;
    const initial = opts.initial || (() => ({}));
    const onChange = opts.onChange || (() => {});
    const load = opts.load || null;
    const save = opts.save || null;

    let state = null;
    let synced = false;        /* host, or snapshot received */
    let snapRequested = false; /* asked the current host once */
    let wasHost = false;
    const pendingIntents = [];

    /****************************************************************
     * Who is the host
     ****************************************************************/

    function hostId() {
        let lo = t.myId;
        for (const id of t.peers.keys())
            if (lo == null || id < lo) lo = id;
        return lo;
    }

    function isHost() { return t.myId != null && t.myId === hostId(); }

    function hostReady() {
        const hid = hostId();
        if (hid == null) return false;
        if (hid === t.myId) return true;
        const peer = t.peers.get(hid);
        return !!(peer && peer.ready);
    }

    /****************************************************************
     * State changes
     ****************************************************************/

    function ensureState() {
        if (state == null) state = (load && load()) || initial();
    }

    function changed(why) {
        if (save && isHost()) save(state);
        onChange(state, why);
    }

    /** Host path: turn an intent into deltas, apply and broadcast them. */
    function hostApply(intent, fromId) {
        ensureState();
        const out = applyIntent(state, intent, fromId);
        if (out == null) return;
        const deltas = Array.isArray(out) ? out : [out];
        for (const d of deltas) {
            applyDelta(state, d);
            t.send(channel, { t: "delta", d: d });
        }
        changed("local");
    }

    /****************************************************************
     * Transport wiring
     ****************************************************************/

    function onMsg(msg, fromId) {
        switch (msg.t) {
        case "req":
            /* A joiner wants the current state. Only the host answers. */
            if (isHost()) {
                ensureState();
                t.sendTo(fromId, channel, { t: "snap", s: state });
            }
            break;

        case "snap":
            /* The authoritative starting point. Ignore a late one. */
            if (!isHost() && !synced) {
                state = msg.s;
                synced = true;
                changed("snap");
            }
            break;

        case "intent":
            if (isHost()) hostApply(msg.i, fromId);
            break;

        case "delta":
            /* Hold deltas until the snapshot sets a baseline. */
            if (!isHost() && synced) {
                applyDelta(state, msg.d);
                changed("delta");
            }
            break;
        }
    }

    /** Recompute role and sync after any change in id or roster. */
    function reconcile() {
        if (t.myId == null) return;
        const host = isHost();

        /* A joiner with an empty roster briefly looks like the host until the
         * roster arrives. When a lower id then appears, drop that assumption
         * and sync from the real host. */
        if (wasHost && !host) { synced = false; snapRequested = false; }

        if (host) {
            ensureState();
            synced = true;
            /* Intents queued before we knew our role apply locally now. */
            while (pendingIntents.length) hostApply(pendingIntents.shift(), t.myId);
            if (!wasHost) changed("host");
        } else if (hostReady()) {
            const hid = hostId();
            if (!synced && !snapRequested) {
                t.sendTo(hid, channel, { t: "req" });
                snapRequested = true;
            }
            while (pendingIntents.length)
                t.sendTo(hid, channel, { t: "intent", i: pendingIntents.shift() });
        }
        wasHost = host;
    }

    t.on(channel, onMsg);
    t.onSelf(() => {
        /* A fresh join or a reconnect: resync from whoever is host now. */
        synced = isHost();
        snapRequested = false;
        wasHost = false;
        reconcile();
    });
    t.onPeer(reconcile, reconcile);
    t.onReady(reconcile);

    /****************************************************************
     * App-facing API
     ****************************************************************/

    function intent(i) {
        if (isHost()) {
            hostApply(i, t.myId);
        } else if (hostReady()) {
            t.sendTo(hostId(), channel, { t: "intent", i: i });
        } else {
            pendingIntents.push(i);
        }
    }

    return {
        intent,
        get state() { return state; },
        get isHost() { return isHost(); },
        get hostId() { return hostId(); },
        get synced() { return synced; },
    };
}

/* A classic <script> already makes createHostState global; this also exposes
 * it when the file is imported as a module, which the test does. */
globalThis.createHostState = createHostState;
