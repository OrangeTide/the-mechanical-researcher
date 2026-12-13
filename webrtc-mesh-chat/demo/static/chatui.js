"use strict";

/* chatui.js : the chat app as a reusable component.
 *
 * It registers the "chat" channel on the transport and wires a message log and
 * a composer. Both the chat page and the map page mount one, so chat rides
 * whatever room the page joined. It owns only the log and the composer; the
 * page keeps the roster, the status pill, and the join gate.
 *
 *   const chat = createChatUI({
 *       log: "log", form: "composer", input: "text", send: "send",
 *       selfName: () => myName,   // current nickname, for labelling my lines
 *   });
 *
 * The returned object exposes addEvent(text) so the page can drop its own
 * lines into the same log.
 */

function createChatUI(opts) {
    const log = document.getElementById(opts.log);
    const form = document.getElementById(opts.form);
    const input = document.getElementById(opts.input);
    const sendBtn = document.getElementById(opts.send);
    const selfName = opts.selfName || (() => "you");

    function addMessage(who, text, mine) {
        const p = document.createElement("p");
        p.className = "msg" + (mine ? " mine" : "");
        const w = document.createElement("span");
        w.className = "who";
        w.textContent = who;
        p.appendChild(w);
        p.appendChild(document.createTextNode(text));
        log.appendChild(p);
        log.scrollTop = log.scrollHeight;
    }

    function addEvent(text) {
        const p = document.createElement("p");
        p.className = "event";
        p.textContent = text;
        log.appendChild(p);
        log.scrollTop = log.scrollHeight;
    }

    function setComposerEnabled(on) {
        input.disabled = !on;
        sendBtn.disabled = !on;
        input.placeholder = on ? "message" : "reconnecting...";
    }

    webp2p.on("chat", (msg, fromId) => {
        const peer = webp2p.peers.get(fromId);
        addMessage(peer ? peer.name : "peer", msg.text, false);
    });
    webp2p.onPeer((p) => addEvent(p.name + " joined"),
                  (p) => addEvent(p.name + " left"));
    webp2p.onReady((p) => addEvent("connected to " + p.name));
    webp2p.onNotice(addEvent);
    webp2p.onStatus((state) => setComposerEnabled(state === "online"));

    form.addEventListener("submit", (e) => {
        e.preventDefault();
        const text = input.value.trim();
        if (!text) return;
        webp2p.send("chat", { text: text });
        addMessage(selfName() + " (you)", text, true);
        input.value = "";
    });

    return { addEvent, addMessage };
}

/* A classic <script> already makes this global; this also covers module use. */
globalThis.createChatUI = createChatUI;
