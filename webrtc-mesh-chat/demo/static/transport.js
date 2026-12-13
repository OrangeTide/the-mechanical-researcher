"use strict";

/* webp2p transport.
 *
 * This is the reusable spine. It owns the signaling WebSocket, the full mesh
 * of WebRTC DataChannels, and the presence roster. It knows nothing about any
 * particular application. Chat is just one app built on top of it, in chat.js.
 *
 * Every DataChannel message is a small JSON envelope tagged with a channel in
 * the "c" field. An app registers for a channel and the transport dispatches
 * to it. The signaling server never sees these envelopes; they ride the
 * DataChannels peer to peer, so whatever an app sends stays off the relay.
 *
 * API (the global `webp2p`):
 *   webp2p.join(room, name)        connect and enter a room.
 *   webp2p.leave()                 close the socket and tear down the mesh.
 *   webp2p.send(channel, payload)  broadcast an envelope to every peer.
 *   webp2p.sendTo(id, channel, payload)
 *                                  send to one peer, e.g. a state-sync reply.
 *   webp2p.on(channel, handler)    register an app. handler(payload, fromId).
 *   webp2p.onPeer(join, leave)     presence. join(peer) / leave(peer).
 *   webp2p.onReady(fn)             a peer's DataChannel opened. fn(peer).
 *   webp2p.onStatus(fn)            socket state. fn(state, label).
 *   webp2p.onNotice(fn)            human-facing transport notice. fn(text).
 *   webp2p.onSelf(fn)              our id was assigned (join or reconnect).
 *                                  fn(myId).
 *   webp2p.peers                   Map of id -> { id, name, ready }.
 *   webp2p.myId / webp2p.myName    this client's identity.
 *
 * Set SIGNAL_ORIGIN to the host running the signaling server. Both the
 * credential fetch and the WebSocket use it. The value below points the live
 * demo at the signaling server that backs this article, so the published page
 * works without setup. To run your own, change it to your signaling host. A
 * ?signal= query argument can redirect signaling to another host while
 * prototyping, but only when ALLOW_SIGNAL_OVERRIDE is on. It ships off and the
 * deploy forces it off, so a production page ignores ?signal=: otherwise a
 * crafted link could point a victim's signaling at an attacker's server and let
 * it broker the whole mesh. Turn it on in a local checkout to test against
 * another signaling host.
 */

const webp2p = (function () {
    const SIGNAL_ORIGIN = "https://wildcat.rm-f.net";
    const ALLOW_SIGNAL_OVERRIDE = false;

    const params = new URLSearchParams(location.search);
    const override = ALLOW_SIGNAL_OVERRIDE ? params.get("signal") : null;
    const signalOrigin = override || SIGNAL_ORIGIN;

    /* The room secret rides the URL fragment (#...key=SECRET), not the query, so
     * it never reaches the page host's logs or Referer headers. It is read once
     * and sent to the signaling server with the room. An empty key means an open
     * room. See HARDEN/DESIGN-room-secret.md. */
    const roomKey =
        new URLSearchParams(location.hash.replace(/^#/, "")).get("key") || "";
    const credsUrl = signalOrigin.replace(/\/+$/, "") + "/turn-creds";
    const wsBase = signalOrigin.replace(/^http/, "ws").replace(/\/+$/, "");

    /* One DataChannel per peer carries every app's envelopes. */
    const CHANNEL_LABEL = "webp2p";

    let myId = null;
    let myName = "guest";
    let room = "lobby";
    let ws = null;
    let iceConfig = { iceServers: [] };

    /* id -> { id, name, pc, dc, ready, pending[] } */
    const peers = new Map();

    /* App and event registrations. */
    const channelHandlers = new Map();  /* channel -> handler(payload, fromId) */
    const peerJoinCbs = [];
    const peerLeaveCbs = [];
    const readyCbs = [];
    const statusCbs = [];
    const noticeCbs = [];
    const selfCbs = [];

    let reconnectTimer = null;
    let reconnectDelay = 1000;
    let everConnected = false;
    let closing = false;

    /****************************************************************
     * Event dispatch
     ****************************************************************/

    function emitStatus(state, label) {
        for (const fn of statusCbs) fn(state, label);
    }

    function emitNotice(text) {
        for (const fn of noticeCbs) fn(text);
    }

    function emitPeerJoin(peer) {
        for (const fn of peerJoinCbs) fn(peer);
    }

    function emitPeerLeave(peer) {
        for (const fn of peerLeaveCbs) fn(peer);
    }

    function emitReady(peer) {
        for (const fn of readyCbs) fn(peer);
    }

    function emitSelf(id) {
        for (const fn of selfCbs) fn(id);
    }

    /** Hand an inbound envelope to the app that registered its channel. */
    function dispatch(envelope, fromId) {
        const handler = channelHandlers.get(envelope.c);
        if (handler) handler(envelope, fromId);
    }

    /****************************************************************
     * Signaling
     ****************************************************************/

    function sig(obj) {
        if (ws && ws.readyState === WebSocket.OPEN) ws.send(JSON.stringify(obj));
    }

    async function join(r, name) {
        room = r || "lobby";
        myName = name || "guest";
        closing = false;
        try {
            const res = await fetch(credsUrl);
            iceConfig = await res.json();
        } catch (e) {
            /* No credentials means no TURN relay, only direct and STUN paths.
             * Carry on; many peers still connect. */
            emitNotice("could not fetch TURN credentials, trying without relay");
            iceConfig = { iceServers: [] };
        }
        openSocket();
    }

    function leave() {
        closing = true;
        clearTimeout(reconnectTimer);
        resetPeers();
        if (ws) { try { ws.close(); } catch (e) {} }
    }

    /** Drop the whole mesh. A reconnect gets a fresh id and rebuilds it. */
    function resetPeers() {
        for (const id of [...peers.keys()]) dropPeer(id, false);
        myId = null;
    }

    function openSocket() {
        const url = wsBase + "?room=" + encodeURIComponent(room) +
                    "&name=" + encodeURIComponent(myName) +
                    (roomKey ? "&key=" + encodeURIComponent(roomKey) : "");
        ws = new WebSocket(url, "webrtc-signal");
        emitStatus("connecting", everConnected ? "reconnecting" : "connecting");

        ws.onopen = () => {
            everConnected = true;
            reconnectDelay = 1000;
            emitStatus("online", "online");
        };
        ws.onmessage = (ev) => handleSignal(JSON.parse(ev.data));
        ws.onerror = () => { try { ws.close(); } catch (e) {} };
        ws.onclose = () => {
            if (closing) return;
            emitStatus("offline", "reconnecting");
            resetPeers();
            if (everConnected) emitNotice("connection lost, reconnecting...");
            clearTimeout(reconnectTimer);
            reconnectTimer = setTimeout(openSocket, reconnectDelay);
            reconnectDelay = Math.min(reconnectDelay * 2, 15000);
        };
    }

    function handleSignal(msg) {
        switch (msg.type) {
        case "welcome":
            myId = msg.id;
            emitSelf(myId);
            break;

        case "roster":
            /* These people were here first, so I open the connections. */
            for (const p of msg.peers)
                startPeer(p.id, p.name, true);
            break;

        case "peer-joined":
            /* A newcomer. It will offer to me, so I only note it here. */
            if (!peers.has(msg.id)) {
                const peer = newPeerRecord(msg.id, msg.name);
                peers.set(msg.id, peer);
                emitPeerJoin(peer);
            }
            break;

        case "peer-left":
            dropPeer(msg.id, true);
            break;

        case "offer":
            if (msg.to === myId) onOffer(msg);
            break;
        case "answer":
            if (msg.to === myId) onAnswer(msg);
            break;
        case "ice":
            if (msg.to === myId) onIce(msg);
            break;
        }
    }

    /****************************************************************
     * WebRTC mesh
     ****************************************************************/

    function newPeerRecord(id, name) {
        return { id: id, name: name, pc: null, dc: null, ready: false,
                 pending: [] };
    }

    function makeConnection(id, peer) {
        const pc = new RTCPeerConnection(iceConfig);
        peer.pc = pc;

        pc.onicecandidate = (e) => {
            if (e.candidate)
                sig({ type: "ice", from: myId, to: id, candidate: e.candidate });
        };
        pc.onconnectionstatechange = () => {
            if (pc.connectionState === "failed" ||
                pc.connectionState === "closed")
                dropPeer(id, true);
        };
        return pc;
    }

    function wireChannel(peer, dc) {
        peer.dc = dc;
        dc.onopen = () => {
            peer.ready = true;
            emitReady(peer);
        };
        dc.onclose = () => { peer.ready = false; };
        dc.onmessage = (e) => {
            let envelope;
            try { envelope = JSON.parse(e.data); } catch (err) { return; }
            if (envelope && typeof envelope.c === "string")
                dispatch(envelope, peer.id);
        };
    }

    async function startPeer(id, name, initiator) {
        if (peers.has(id) && peers.get(id).pc) return;
        const peer = peers.get(id) || newPeerRecord(id, name);
        peer.name = name;
        peers.set(id, peer);

        const pc = makeConnection(id, peer);
        if (initiator) {
            wireChannel(peer, pc.createDataChannel(CHANNEL_LABEL));
            const offer = await pc.createOffer();
            await pc.setLocalDescription(offer);
            sig({ type: "offer", from: myId, to: id, name: myName,
                  sdp: pc.localDescription });
        } else {
            pc.ondatachannel = (e) => wireChannel(peer, e.channel);
        }
    }

    async function onOffer(msg) {
        if (!peers.has(msg.from))
            peers.set(msg.from, newPeerRecord(msg.from, msg.name || "guest"));
        const peer = peers.get(msg.from);
        if (msg.name) peer.name = msg.name;
        if (!peer.pc) makeConnection(msg.from, peer);
        if (!peer.dc)
            peer.pc.ondatachannel = (e) => wireChannel(peer, e.channel);

        await peer.pc.setRemoteDescription(msg.sdp);
        await flushPending(peer);
        const answer = await peer.pc.createAnswer();
        await peer.pc.setLocalDescription(answer);
        sig({ type: "answer", from: myId, to: msg.from,
              sdp: peer.pc.localDescription });
    }

    async function onAnswer(msg) {
        const peer = peers.get(msg.from);
        if (!peer || !peer.pc) return;
        await peer.pc.setRemoteDescription(msg.sdp);
        await flushPending(peer);
    }

    async function onIce(msg) {
        const peer = peers.get(msg.from);
        if (!peer || !peer.pc) return;
        /* A candidate can arrive before the remote description is set. Hold it
         * until there is somewhere to put it. */
        if (!peer.pc.remoteDescription) {
            peer.pending.push(msg.candidate);
            return;
        }
        try { await peer.pc.addIceCandidate(msg.candidate); }
        catch (e) { /* stale */ }
    }

    async function flushPending(peer) {
        while (peer.pending.length) {
            try { await peer.pc.addIceCandidate(peer.pending.shift()); }
            catch (e) { /* stale */ }
        }
    }

    function dropPeer(id, announce) {
        const peer = peers.get(id);
        if (!peer) return;
        if (peer.pc) { try { peer.pc.close(); } catch (e) {} }
        peers.delete(id);
        if (announce) emitPeerLeave(peer);
    }

    /****************************************************************
     * App-facing send
     ****************************************************************/

    /** Put the channel tag on the payload and frame it. */
    function frame(channel, payload) {
        return JSON.stringify(Object.assign({ c: channel }, payload));
    }

    function send(channel, payload) {
        const data = frame(channel, payload);
        for (const [, peer] of peers)
            if (peer.dc && peer.dc.readyState === "open") peer.dc.send(data);
    }

    function sendTo(id, channel, payload) {
        const peer = peers.get(id);
        if (peer && peer.dc && peer.dc.readyState === "open")
            peer.dc.send(frame(channel, payload));
    }

    /****************************************************************
     * Registration
     ****************************************************************/

    function on(channel, handler) { channelHandlers.set(channel, handler); }
    function onPeer(j, l) { if (j) peerJoinCbs.push(j); if (l) peerLeaveCbs.push(l); }
    function onReady(fn) { readyCbs.push(fn); }
    function onStatus(fn) { statusCbs.push(fn); }
    function onNotice(fn) { noticeCbs.push(fn); }
    function onSelf(fn) { selfCbs.push(fn); }

    window.addEventListener("beforeunload", leave);

    return {
        join, leave, send, sendTo,
        on, onPeer, onReady, onStatus, onNotice, onSelf,
        peers,
        get myId() { return myId; },
        get myName() { return myName; },
    };
})();
