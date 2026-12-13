"use strict";

/* webp2p chat page.
 *
 * This is page chrome: the join gate, the roster, and the status pill. The
 * chat itself (the message log and the composer) is the reusable component in
 * chatui.js, the same one the map page mounts. The mesh, presence, and
 * reconnect live in transport.js.
 */

const el = (id) => document.getElementById(id);
const gate = el("gate");

let myName = "guest";
let room = "chat-general";

const params = new URLSearchParams(location.search);

const chat = createChatUI({
    log: "log", form: "composer", input: "text", send: "send",
    selfName: () => myName,
});

/****************************************************************
 * Page chrome
 ****************************************************************/

function setStatus(state, label) {
    const s = el("status");
    s.className = "status " + state;
    s.textContent = label;
}

function renderRoster() {
    const ul = el("roster");
    ul.innerHTML = "";
    const self = document.createElement("li");
    self.className = "self";
    self.textContent = myName + " (you)";
    ul.appendChild(self);
    for (const [, peer] of webp2p.peers) {
        const li = document.createElement("li");
        li.className = peer.ready ? "linked" : "";
        li.textContent = peer.name;
        ul.appendChild(li);
    }
}

webp2p.onStatus((state, label) => { setStatus(state, label); renderRoster(); });
webp2p.onPeer(renderRoster, renderRoster);
webp2p.onReady(renderRoster);
webp2p.onSelf(renderRoster);

/****************************************************************
 * Join gate
 ****************************************************************/

el("join").addEventListener("submit", (e) => {
    e.preventDefault();
    const safe = (s, fb) =>
        (s.replace(/[^A-Za-z0-9 _-]/g, "").trim() || fb);
    room = safe(el("room-in").value, "chat-general");
    myName = safe(el("name-in").value, "guest");
    el("room-label").textContent = room;
    document.title = "webp2p: " + room;
    gate.classList.add("hidden");
    webp2p.join(room, myName);
});

/* A ?room= argument pre-fills the gate, so an embedded widget can name its
 * own room per project page. */
if (params.get("room")) el("room-in").value = params.get("room");
