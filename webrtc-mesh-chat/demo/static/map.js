"use strict";

/* webp2p shared map, a second app on the same transport.
 *
 * A grid of tokens that everyone in the room sees and can move. It is built on
 * the host-authoritative helper in hoststate.js: the host owns the token state,
 * a joiner gets a snapshot, and moves travel as intents that the host turns
 * into deltas. Chat and this map use the same transport and the same mesh; they
 * differ only in the channel and the app logic. The host saves state to its own
 * IndexedDB, so a room reopened in the same browser comes back. See
 * docs/collab-design.md.
 */

const COLS = 16, ROWS = 12, CELL = 40;
const COLORS = ["#ff6b6b", "#ffd166", "#06d6a0", "#5b8cff", "#c77dff",
                "#ff9f68", "#4cc9f0", "#f15bb5"];

const el = (id) => document.getElementById(id);
const gate = el("gate");
const board = el("board");

let myName = "guest";
let room = "map-example";
let localCount = 0;
let draggingId = null;              /* token this client is dragging now */
let editId = null;                  /* token open in the edit popover */
let saved = null;                   /* this room's state read from IndexedDB */
const tokenEls = new Map();         /* id -> element */

const params = new URLSearchParams(location.search);
const clamp = (v, lo, hi) => Math.max(lo, Math.min(hi, v));

/* A token's color arrives from an untrusted host or peer and is assigned to
 * element.style.background. Accept only a plain #rgb or #rrggbb so a crafted
 * value like url(https://attacker/x) cannot turn a render into a request to a
 * third party. Anything else falls back to the neutral default. */
const HEX_COLOR = /^#(?:[0-9a-fA-F]{3}|[0-9a-fA-F]{6})$/;
const safeColor = (c) => (typeof c === "string" && HEX_COLOR.test(c)) ? c : "#888";

/****************************************************************
 * Host-local persistence
 *
 * Only the host saves, and only to its own browser. A room reopened in the
 * same browser comes back; opened fresh elsewhere it starts empty. That is the
 * deliberate limit of host-local storage. The load/save hooks below feed the
 * hoststate helper, which calls load() for the host's starting state and
 * save() on every change.
 ****************************************************************/

let dbPromise = null;

function db() {
    if (!dbPromise) {
        dbPromise = new Promise((res, rej) => {
            const r = indexedDB.open("webp2p-map", 1);
            r.onupgradeneeded = () => r.result.createObjectStore("rooms");
            r.onsuccess = () => res(r.result);
            r.onerror = () => rej(r.error);
        });
    }
    return dbPromise;
}

async function idbLoad(name) {
    try {
        const d = await db();
        return await new Promise((res) => {
            const rq = d.transaction("rooms", "readonly")
                        .objectStore("rooms").get(name);
            rq.onsuccess = () => res(rq.result || null);
            rq.onerror = () => res(null);
        });
    } catch (e) { return null; }
}

/* put() structure-clones the value when called, so a later mutation of state
 * does not change what was stored. */
async function idbSave(name, state) {
    try {
        const d = await db();
        d.transaction("rooms", "readwrite").objectStore("rooms").put(state, name);
    } catch (e) { /* storage disabled or full; run without persistence */ }
}

/****************************************************************
 * The map app: tokens moved by intent, last writer wins
 ****************************************************************/

const store = createHostState({
    channel: "map",
    initial: () => ({ tokens: {} }),

    /* Host only. Turn an intent into a delta against the current state. */
    applyIntent(s, i) {
        if (i.op === "add")
            return s.tokens[i.id] ? null
                : { op: "set", id: i.id,
                    token: { x: i.x, y: i.y, color: safeColor(i.color),
                             label: i.label } };
        if (i.op === "move") {
            const t = s.tokens[i.id];
            return t ? { op: "set", id: i.id,
                         token: { x: i.x, y: i.y, color: t.color, label: t.label } }
                     : null;
        }
        if (i.op === "edit") {
            const t = s.tokens[i.id];
            return t ? { op: "set", id: i.id, token: {
                x: t.x, y: t.y,
                color: i.color != null ? safeColor(i.color) : t.color,
                label: i.label != null ? i.label : t.label } } : null;
        }
        if (i.op === "remove")
            return s.tokens[i.id] ? { op: "del", id: i.id } : null;
        return null;
    },

    /* Every peer. Fold a delta into the local replica. */
    applyDelta(s, d) {
        if (d.op === "set") s.tokens[d.id] = d.token;
        else if (d.op === "del") delete s.tokens[d.id];
    },

    /* Host-local persistence. load() reads what the gate preloaded for this
     * room; save() writes the current state back on every change. */
    load: () => saved,
    save: (s) => idbSave(room, s),

    onChange: renderTokens,
});

/* The store is the public surface, handy for embedding and for the test. */
window.mapStore = store;

/* The same chat component the chat page uses, mounted beneath the board so a
 * room can talk while it plays. It rides this room's mesh on the chat channel,
 * separate from the map channel. */
const chat = createChatUI({
    log: "log", form: "composer", input: "text", send: "send",
    selfName: () => myName,
});

/****************************************************************
 * Rendering
 ****************************************************************/

function placeEl(elem, x, y) {
    elem.style.left = (x * CELL) + "px";
    elem.style.top = (y * CELL) + "px";
}

function makeTokenEl(id) {
    const d = document.createElement("div");
    d.className = "token";
    d.dataset.id = id;
    const label = document.createElement("span");
    label.className = "label";
    d.appendChild(label);
    return d;
}

function renderTokens() {
    if (!store.state) return;
    const tokens = store.state.tokens;
    const seen = new Set();
    for (const id in tokens) {
        const t = tokens[id];
        seen.add(id);
        let elem = tokenEls.get(id);
        if (!elem) {
            elem = makeTokenEl(id);
            tokenEls.set(id, elem);
            board.appendChild(elem);
        }
        elem.querySelector(".label").textContent = t.label || "";
        elem.style.background = safeColor(t.color);
        /* Do not yank a token out from under the pointer mid-drag. */
        if (id !== draggingId) placeEl(elem, t.x, t.y);
    }
    for (const [id, elem] of tokenEls)
        if (!seen.has(id)) { elem.remove(); tokenEls.delete(id); }
    if (editId != null && !tokens[editId]) closeEditor();
}

function renderRoster() {
    const ul = el("roster");
    ul.innerHTML = "";
    const host = store.hostId;
    const self = document.createElement("li");
    self.className = "self" + (host != null && host === webp2p.myId ? " host" : "");
    self.textContent = myName + " (you)";
    ul.appendChild(self);
    for (const [id, peer] of webp2p.peers) {
        const li = document.createElement("li");
        li.className = (host != null && host === id) ? "host" : "";
        li.textContent = peer.name;
        ul.appendChild(li);
    }
}

function setStatus(state, label) {
    const s = el("status");
    s.className = "status " + state;
    s.textContent = label;
}

/****************************************************************
 * Transport wiring
 ****************************************************************/

webp2p.onStatus((state, label) => {
    setStatus(state, label);
    el("add").disabled = state !== "online";
    renderRoster();
});
webp2p.onPeer(renderRoster, renderRoster);
webp2p.onReady(renderRoster);
webp2p.onSelf(renderRoster);

/****************************************************************
 * Interaction
 ****************************************************************/

/* Pick the empty cell nearest the middle, so a new token lands where it is
 * easy to see rather than in a corner. */
function freeCell() {
    const taken = new Set();
    const tokens = (store.state && store.state.tokens) || {};
    for (const id in tokens) taken.add(tokens[id].x + "," + tokens[id].y);
    const cx = Math.floor(COLS / 2), cy = Math.floor(ROWS / 2);
    const cells = [];
    for (let y = 0; y < ROWS; y++)
        for (let x = 0; x < COLS; x++) cells.push({ x, y });
    cells.sort((a, b) =>
        (Math.abs(a.x - cx) + Math.abs(a.y - cy)) -
        (Math.abs(b.x - cx) + Math.abs(b.y - cy)));
    for (const c of cells) if (!taken.has(c.x + "," + c.y)) return c;
    return { x: cx, y: cy };
}

el("add").addEventListener("click", () => {
    const { x, y } = freeCell();
    const id = "t" + webp2p.myId + "_" + (++localCount);
    const color = COLORS[(webp2p.myId + localCount) % COLORS.length];
    const label = (myName[0] || "?").toUpperCase();
    store.intent({ op: "add", id, x, y, color, label });
});

function cellFromEvent(e) {
    const r = board.getBoundingClientRect();
    return {
        x: clamp(Math.floor((e.clientX - r.left) / CELL), 0, COLS - 1),
        y: clamp(Math.floor((e.clientY - r.top) / CELL), 0, ROWS - 1),
    };
}

let drag = null;
let lastSent = 0;

board.addEventListener("pointerdown", (e) => {
    if (e.button !== 0) return;             /* left button drags; right edits */
    const elem = e.target.closest(".token");
    if (!elem) return;
    const t = store.state && store.state.tokens[elem.dataset.id];
    if (!t) return;
    closeEditor();
    /* Seed from the token's current cell. A click that never moves must leave
     * the token where it is, not send it to (-1,-1). */
    drag = { id: elem.dataset.id, el: elem, x: t.x, y: t.y,
             startX: t.x, startY: t.y };
    draggingId = drag.id;
    elem.classList.add("dragging");
    try { elem.setPointerCapture(e.pointerId); } catch (err) { /* synthetic */ }
});

board.addEventListener("pointermove", (e) => {
    if (!drag) return;
    const c = cellFromEvent(e);
    if (c.x === drag.x && c.y === drag.y) return;
    drag.x = c.x;
    drag.y = c.y;
    placeEl(drag.el, c.x, c.y);
    /* Stream the drag, but not every pixel. The drop sends the final cell. */
    const now = performance.now();
    if (now - lastSent > 60) {
        lastSent = now;
        store.intent({ op: "move", id: drag.id, x: c.x, y: c.y });
    }
});

board.addEventListener("pointerup", () => {
    if (!drag) return;
    /* Only a real move sends an intent; a plain click sends nothing. */
    if (drag.x !== drag.startX || drag.y !== drag.startY)
        store.intent({ op: "move", id: drag.id, x: drag.x, y: drag.y });
    drag.el.classList.remove("dragging");
    draggingId = null;
    drag = null;
    renderTokens();
});

board.addEventListener("dblclick", (e) => {
    const elem = e.target.closest(".token");
    if (elem) store.intent({ op: "remove", id: elem.dataset.id });
});

/****************************************************************
 * Edit popover: right-click a token to relabel or recolor it
 ****************************************************************/

const editor = el("editor");
const editLabel = el("edit-label");
const editColors = el("edit-colors");

for (const c of COLORS) {
    const sw = document.createElement("button");
    sw.type = "button";
    sw.className = "swatch";
    sw.style.background = c;
    sw.addEventListener("click", () => {
        if (editId != null) store.intent({ op: "edit", id: editId, color: c });
    });
    editColors.appendChild(sw);
}

function openEditor(elem) {
    const t = store.state && store.state.tokens[elem.dataset.id];
    if (!t) return;
    editId = elem.dataset.id;
    editLabel.value = t.label || "";
    editor.style.left = (elem.offsetLeft) + "px";
    editor.style.top = (elem.offsetTop + CELL + 4) + "px";
    editor.classList.remove("hidden");
    editLabel.focus();
    editLabel.select();
}

function closeEditor() {
    editor.classList.add("hidden");
    editId = null;
}

board.addEventListener("contextmenu", (e) => {
    const elem = e.target.closest(".token");
    if (!elem) return;
    e.preventDefault();
    openEditor(elem);
});

editLabel.addEventListener("input", () => {
    if (editId == null) return;
    const label = editLabel.value.replace(/[^A-Za-z0-9]/g, "").toUpperCase().slice(0, 3);
    editLabel.value = label;
    store.intent({ op: "edit", id: editId, label });
});

/* Close on Escape or a click outside the popover and off any token. */
document.addEventListener("keydown", (e) => { if (e.key === "Escape") closeEditor(); });
document.addEventListener("pointerdown", (e) => {
    if (editor.classList.contains("hidden")) return;
    if (editor.contains(e.target) || e.target.closest(".token")) return;
    closeEditor();
});

/****************************************************************
 * Join gate
 ****************************************************************/

el("join").addEventListener("submit", async (e) => {
    e.preventDefault();
    const safe = (s, fb) => (s.replace(/[^A-Za-z0-9 _-]/g, "").trim() || fb);
    room = safe(el("room-in").value, "map-example");
    myName = safe(el("name-in").value, "guest");
    el("room-label").textContent = room;
    document.title = "webp2p map: " + room;
    gate.classList.add("hidden");
    /* Read any state this browser saved for the room, so that if we become
     * the host we start from it. A non-host ignores it and takes a snapshot. */
    const prior = await idbLoad(room);
    saved = (prior && prior.tokens) ? prior : null;
    webp2p.join(room, myName);
});

if (params.get("room")) el("room-in").value = params.get("room");
