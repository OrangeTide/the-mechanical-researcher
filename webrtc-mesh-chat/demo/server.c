/* server.c : WebRTC signaling and TURN-credential server for webp2p */

#include <libwebsockets.h>
#include <openssl/hmac.h>
#include <openssl/evp.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <ctype.h>
#include <stdint.h>
#include <errno.h>
#include <unistd.h>
#include <ifaddrs.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define MAX_CLIENTS 256
#define MAX_PAYLOAD 8192
#define MAX_ROOM_LEN 64
#define MAX_NAME_LEN 32
#define MAX_KEY_LEN 64
#define QUEUE_SIZE 64
#define MAX_ORIGINS 16

/* Per-room client cap. Bounds the relay fan-out and the roster size, and stops
 * one room from using every global slot. The README puts the intended scale at
 * tens of people and warns against a large mesh, so 32 is generous. */
#define MAX_ROOM_CLIENTS 32

/* Per-sender relay rate limit, a token bucket in messages. A WebRTC handshake
 * is a short burst of SDP and ICE, so a 100-message burst refilling at 50/s is
 * ample for a real peer and caps what a flooder can push onto every other
 * peer's queue. */
#define RL_RATE 50.0
#define RL_BURST 100.0

/****************************************************************
 * Configuration, read once from the environment in main().
 ****************************************************************/

struct config {
    const char *turn_secret;
    const char *turn_url;
    const char *turns_url;
    const char *stun_url;
    long turn_ttl;
    const char *bind_addr;
    int port;
    char *origins[MAX_ORIGINS];
    int origin_count;
    int require_room_key;   /* when set, a room cannot be opened with an empty key */
};

static struct config cfg;

/****************************************************************
 * Client slots and per-client outbound ring buffer.
 ****************************************************************/

struct queued_msg {
    char data[LWS_PRE + MAX_PAYLOAD];
    size_t len;
};

struct client_node {
    struct lws *wsi;
    int id;
    char room[MAX_ROOM_LEN];
    char name[MAX_NAME_LEN];
    char key[MAX_KEY_LEN];  /* room secret this client presented (may be empty) */
    struct queued_msg queue[QUEUE_SIZE];
    int q_head;
    int q_tail;
    int q_count;
    double rl_tokens;       /* relay rate-limit bucket, in messages */
    lws_usec_t rl_last;     /* when the bucket was last refilled */
};

static struct client_node clients[MAX_CLIENTS];
static int next_client_id = 1;

/** Push a message onto one client's ring buffer and ask to drain it.
 *
 * Drops the oldest message when the buffer is full, so a slow or stalled
 * peer cannot wedge the sender.
 */
static void
enqueue_msg(struct client_node *c, const void *payload, size_t len)
{
    if (!c->wsi || len == 0 || len > MAX_PAYLOAD) return;
    if (c->q_count >= QUEUE_SIZE) {
        c->q_head = (c->q_head + 1) % QUEUE_SIZE;
        c->q_count--;
    }
    memcpy(&c->queue[c->q_tail].data[LWS_PRE], payload, len);
    c->queue[c->q_tail].len = len;
    c->q_tail = (c->q_tail + 1) % QUEUE_SIZE;
    c->q_count++;
    lws_callback_on_writable(c->wsi);
}

/****************************************************************
 * Origins, names, and credentials.
 ****************************************************************/

/** Return the given origin if it is on the allowlist, else NULL.
 *
 * The returned pointer is the stored copy, safe to echo into a header.
 */
static const char *
allowed_origin(const char *origin)
{
    if (!origin || !origin[0]) return NULL;
    for (int i = 0; i < cfg.origin_count; i++)
        if (strcmp(cfg.origins[i], origin) == 0)
            return cfg.origins[i];
    return NULL;
}

/** Copy a query-argument value into dst, keeping only safe characters.
 *
 * Keeps letters, digits, dash, underscore, and space. Everything else is
 * dropped. Applies fallback when the result would be empty. This is what lets
 * the rest of the server build JSON without an escaper: the values can never
 * contain a quote, a brace, or a control character.
 */
static void
sanitize(const char *src, char *dst, size_t dstsz, const char *fallback)
{
    size_t j = 0;
    if (src) {
        for (size_t i = 0; src[i] && j < dstsz - 1; i++) {
            unsigned char ch = (unsigned char)src[i];
            if (isalnum(ch) || ch == '-' || ch == '_' || ch == ' ')
                dst[j++] = (char)ch;
        }
    }
    dst[j] = '\0';
    if (j == 0) {
        strncpy(dst, fallback, dstsz - 1);
        dst[dstsz - 1] = '\0';
    }
}

/** Read one WebSocket URL query argument, sanitized, with a fallback.
 *
 * lws returns either "key=value" or "value" depending on version, so skip a
 * leading copy of the key when present.
 */
static void
read_urlarg(struct lws *wsi, const char *key, char *dst, size_t dstsz,
            const char *fallback)
{
    char buf[256] = {0};
    const char *val = NULL;
    size_t keylen = strlen(key);

    if (lws_get_urlarg_by_name(wsi, key, buf, sizeof(buf)) != NULL)
        val = (strncmp(buf, key, keylen) == 0) ? buf + keylen : buf;
    sanitize(val, dst, dstsz, fallback);
}

/** Build time-limited coturn credentials into caller buffers.
 *
 * The username is "<expiry>:guest" and the credential is the base64 of
 * HMAC-SHA1(secret, username), which is what coturn's use-auth-secret mode
 * recomputes and checks.
 */
static void
generate_turn_creds(char *out_user, size_t user_sz, char *out_pass,
                    size_t pass_sz)
{
    time_t expiry = time(NULL) + cfg.turn_ttl;
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_len = 0;

    snprintf(out_user, user_sz, "%ld:guest", (long)expiry);
    HMAC(EVP_sha1(), cfg.turn_secret, strlen(cfg.turn_secret),
         (unsigned char *)out_user, strlen(out_user), digest, &digest_len);
    (void)pass_sz; /* 28 base64 chars from a 20-byte digest, always fits. */
    EVP_EncodeBlock((unsigned char *)out_pass, digest, digest_len);
}

/****************************************************************
 * HTTPS handler: GET /turn-creds, with CORS against the allowlist.
 ****************************************************************/

static void
add_cors(struct lws *wsi, const char *origin, unsigned char **p,
         unsigned char *end)
{
    lws_add_http_header_by_name(wsi,
        (unsigned char *)"Access-Control-Allow-Origin:",
        (unsigned char *)origin, strlen(origin), p, end);
    lws_add_http_header_by_name(wsi, (unsigned char *)"Vary:",
        (unsigned char *)"Origin", 6, p, end);
}

static int
callback_http(struct lws *wsi, enum lws_callback_reasons reason,
              void *user, void *in, size_t len)
{
    switch (reason) {
    case LWS_CALLBACK_HTTP: {
        char uri[128] = {0};
        char origin[256] = {0};
        const char *allow;

        lws_hdr_copy(wsi, uri, sizeof(uri), WSI_TOKEN_GET_URI);
        lws_hdr_copy(wsi, origin, sizeof(origin), WSI_TOKEN_ORIGIN);
        allow = allowed_origin(origin);

        /* CORS preflight. */
        if (lws_hdr_total_length(wsi, WSI_TOKEN_OPTIONS_URI) > 0) {
            unsigned char buf[LWS_PRE + 512];
            unsigned char *p = &buf[LWS_PRE], *end = &buf[sizeof(buf) - 1];
            lws_add_http_common_headers(wsi, HTTP_STATUS_NO_CONTENT, NULL,
                                        0, &p, end);
            if (allow) add_cors(wsi, allow, &p, end);
            lws_add_http_header_by_name(wsi,
                (unsigned char *)"Access-Control-Allow-Methods:",
                (unsigned char *)"GET, OPTIONS", 12, &p, end);
            lws_finalize_write_http_header(wsi, &buf[LWS_PRE], &p, end);
            return lws_http_transaction_completed(wsi);
        }

        if (strcmp(uri, "/turn-creds") == 0) {
            char turn_user[64], turn_pass[64], entries[512], json[768];
            int n = 0, json_len;
            unsigned char buf[LWS_PRE + 1024];
            unsigned char *p = &buf[LWS_PRE], *end = &buf[sizeof(buf) - 1];

            /* The credential itself is only for an allowed origin. Gate the
             * body, not just the CORS header: a browser fetch of the client is
             * always cross-origin to the signaling host, so it carries an
             * Origin, while a bare request that sends none must not mint a
             * usable TURN credential. */
            if (!allow) {
                lws_return_http_status(wsi, HTTP_STATUS_FORBIDDEN, NULL);
                return lws_http_transaction_completed(wsi);
            }

            generate_turn_creds(turn_user, sizeof(turn_user),
                                turn_pass, sizeof(turn_pass));

            /* STUN first, then the relay. When TURNS is configured, both
             * relay URLs share one entry and one credential. */
            if (cfg.stun_url)
                n += snprintf(entries + n, sizeof(entries) - n,
                              "{\"urls\":\"%s\"},", cfg.stun_url);
            if (cfg.turns_url)
                n += snprintf(entries + n, sizeof(entries) - n,
                    "{\"urls\":[\"%s\",\"%s\"],\"username\":\"%s\","
                    "\"credential\":\"%s\"}",
                    cfg.turn_url, cfg.turns_url, turn_user, turn_pass);
            else
                n += snprintf(entries + n, sizeof(entries) - n,
                    "{\"urls\":\"%s\",\"username\":\"%s\","
                    "\"credential\":\"%s\"}",
                    cfg.turn_url, turn_user, turn_pass);

            json_len = snprintf(json, sizeof(json),
                                "{\"iceServers\":[%s]}", entries);

            lws_add_http_common_headers(wsi, HTTP_STATUS_OK,
                "application/json", json_len, &p, end);
            if (allow) add_cors(wsi, allow, &p, end);
            lws_finalize_write_http_header(wsi, &buf[LWS_PRE], &p, end);

            memcpy(&buf[LWS_PRE], json, json_len);
            lws_write(wsi, &buf[LWS_PRE], json_len, LWS_WRITE_HTTP_FINAL);
            return lws_http_transaction_completed(wsi);
        }

        lws_return_http_status(wsi, HTTP_STATUS_NOT_FOUND, NULL);
        return lws_http_transaction_completed(wsi);
    }
    default:
        return lws_callback_http_dummy(wsi, reason, user, in, len);
    }
}

/****************************************************************
 * WebSocket handler: presence plus parse-free handshake relay.
 ****************************************************************/

static struct client_node *
find_client(struct lws *wsi)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].wsi == wsi)
            return &clients[i];
    return NULL;
}

/** Send the roster of everyone already in the newcomer's room.
 *
 * The newcomer uses this list to open one offer per existing peer.
 */
static void
send_roster(struct client_node *to)
{
    char json[MAX_PAYLOAD];
    int n = snprintf(json, sizeof(json), "{\"type\":\"roster\",\"peers\":[");
    int first = 1;

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].wsi == NULL || &clients[i] == to) continue;
        if (strcmp(clients[i].room, to->room) != 0) continue;
        if ((size_t)n > sizeof(json) - 128) break;
        n += snprintf(json + n, sizeof(json) - n, "%s{\"id\":%d,\"name\":\"%s\"}",
                      first ? "" : ",", clients[i].id, clients[i].name);
        first = 0;
    }
    n += snprintf(json + n, sizeof(json) - n, "]}");
    enqueue_msg(to, json, n);
}

/** Send a short presence event to every other client in a room. */
static void
broadcast_presence(const char *room, const struct client_node *except,
                   const char *json, int len)
{
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].wsi == NULL || &clients[i] == except) continue;
        if (strcmp(clients[i].room, room) != 0) continue;
        enqueue_msg(&clients[i], json, len);
    }
}

static int
callback_ws(struct lws *wsi, enum lws_callback_reasons reason,
            void *user, void *in, size_t len)
{
    (void)user;
    switch (reason) {
    case LWS_CALLBACK_ESTABLISHED: {
        char origin[256] = {0};
        lws_hdr_copy(wsi, origin, sizeof(origin), WSI_TOKEN_ORIGIN);
        /* Reject a socket from an origin that is not on the allowlist.
         * The proxy accepts the TCP connection; the policy lives here. */
        if (!allowed_origin(origin)) return -1;

        /* Read the room, name and key first, so the per-room cap and the room
         * key can be checked before a slot is committed. The key rides the URL
         * like room and name; the client keeps it in the page fragment so it
         * stays off the page host. An empty key means an open room. */
        char room[MAX_ROOM_LEN], name[MAX_NAME_LEN], key[MAX_KEY_LEN];
        read_urlarg(wsi, "room=", room, sizeof(room), "lobby");
        read_urlarg(wsi, "name=", name, sizeof(name), "guest");
        read_urlarg(wsi, "key=", key, sizeof(key), "");

        int in_room = 0, free_slot = -1;
        const struct client_node *occupant = NULL;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].wsi == NULL) {
                if (free_slot < 0) free_slot = i;
            } else if (strcmp(clients[i].room, room) == 0) {
                in_room++;
                if (!occupant) occupant = &clients[i];
            }
        }
        /* Refuse the connection outright when the room is full or the whole
         * array is full, rather than accepting an unserviced zombie socket. */
        if (in_room >= MAX_ROOM_CLIENTS || free_slot < 0) return -1;

        /* Room secret (H-012). The first client in a room sets its key; every
         * later client must present the same one. When the room empties the key
         * is forgotten, so the next first client sets it again. REQUIRE_ROOM_KEY
         * forbids opening a room with an empty key. */
        if (occupant) {
            if (strcmp(occupant->key, key) != 0) return -1;
        } else if (cfg.require_room_key && key[0] == '\0') {
            return -1;
        }

        struct client_node *c = &clients[free_slot];
        c->wsi = wsi;
        c->id = next_client_id++;
        c->q_head = c->q_tail = c->q_count = 0;
        c->rl_tokens = RL_BURST;
        c->rl_last = lws_now_usecs();
        memcpy(c->room, room, sizeof(c->room));
        memcpy(c->name, name, sizeof(c->name));
        memcpy(c->key, key, sizeof(c->key));

        char msg[128];
        int n = snprintf(msg, sizeof(msg),
                         "{\"type\":\"welcome\",\"id\":%d}", c->id);
        enqueue_msg(c, msg, n);

        send_roster(c);

        n = snprintf(msg, sizeof(msg),
            "{\"type\":\"peer-joined\",\"id\":%d,\"name\":\"%s\"}",
            c->id, c->name);
        broadcast_presence(c->room, c, msg, n);
        break;
    }

    case LWS_CALLBACK_CLOSED: {
        struct client_node *c = find_client(wsi);
        if (!c) break;

        char room[MAX_ROOM_LEN];
        int left_id = c->id;
        strcpy(room, c->room);
        c->wsi = NULL;
        c->room[0] = c->name[0] = c->key[0] = '\0';
        c->q_count = 0;

        char msg[128];
        int n = snprintf(msg, sizeof(msg),
                         "{\"type\":\"peer-left\",\"id\":%d}", left_id);
        broadcast_presence(room, NULL, msg, n);
        break;
    }

    case LWS_CALLBACK_RECEIVE: {
        if (len == 0 || len > MAX_PAYLOAD) break;
        struct client_node *sender = find_client(wsi);
        if (!sender) break;

        /* Refill the sender's token bucket and drop this frame if it is over
         * rate, so one peer cannot flood every other peer's queue. */
        lws_usec_t now = lws_now_usecs();
        sender->rl_tokens += ((double)(now - sender->rl_last) / 1e6) * RL_RATE;
        if (sender->rl_tokens > RL_BURST) sender->rl_tokens = RL_BURST;
        sender->rl_last = now;
        if (sender->rl_tokens < 1.0) break;
        sender->rl_tokens -= 1.0;

        /* Relay handshake traffic to the rest of the room untouched. The
         * browser ignores anything whose "to" is not its own id. */
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].wsi == NULL || &clients[i] == sender) continue;
            if (strcmp(clients[i].room, sender->room) != 0) continue;
            enqueue_msg(&clients[i], in, len);
        }
        break;
    }

    case LWS_CALLBACK_SERVER_WRITEABLE: {
        struct client_node *c = find_client(wsi);
        if (!c || c->q_count == 0) break;

        struct queued_msg *m = &c->queue[c->q_head];
        lws_write(wsi, (unsigned char *)&m->data[LWS_PRE], m->len,
                  LWS_WRITE_TEXT);
        c->q_head = (c->q_head + 1) % QUEUE_SIZE;
        c->q_count--;
        if (c->q_count > 0) lws_callback_on_writable(wsi);
        break;
    }

    default:
        break;
    }
    return 0;
}

static struct lws_protocols protocols[] = {
    { "http", callback_http, 0, 0, 0, NULL, 0 },
    { "webrtc-signal", callback_ws, 0, MAX_PAYLOAD, 0, NULL, 0 },
    { NULL, NULL, 0, 0, 0, NULL, 0 },
};

/* Keep idle signaling sockets alive. After the WebRTC handshake the socket
 * carries no traffic, so without this a proxy or NAT drops it. The server
 * sends a PING after 20s idle and hangs up a peer that has not answered a
 * PING by 50s. */
static const lws_retry_bo_t keepalive = {
    .secs_since_valid_ping = 20,
    .secs_since_valid_hangup = 50,
};

/****************************************************************
 * Startup.
 ****************************************************************/

/** Split a comma-separated origin list into cfg.origins.
 *
 * Operates on a copy of the environment string, which it keeps for the life
 * of the process.
 */
static void
parse_origins(const char *list)
{
    char *copy = strdup(list);
    if (!copy) return;
    for (char *tok = strtok(copy, ","); tok && cfg.origin_count < MAX_ORIGINS;
         tok = strtok(NULL, ",")) {
        while (*tok == ' ') tok++;
        if (*tok) cfg.origins[cfg.origin_count++] = tok;
    }
}

static const char *
env_or(const char *key, const char *fallback)
{
    const char *v = getenv(key);
    return (v && v[0]) ? v : fallback;
}

/** True when addr names a loopback the kernel will not route off the box. */
static int
is_loopback_addr(const char *addr)
{
    return addr && (strcmp(addr, "localhost") == 0 ||
                    strncmp(addr, "127.", 4) == 0 ||
                    strcmp(addr, "::1") == 0);
}

/** Try to bind addr with a throwaway socket that sets no SO_REUSEADDR.
 *
 * A wildcard listener already holding the port makes this fail with EADDRINUSE;
 * a loopback-only bind leaves the address free. Returns 1 for the wildcard case,
 * 0 for free, -1 on any other error. For IPv6 the probe is set V6ONLY so it
 * tests the IPv6 listener alone.
 */
static int
probe_bind(const struct sockaddr *sa, socklen_t salen, int family)
{
    int fd = socket(family, SOCK_STREAM, 0), rc, err;

    if (fd < 0) return -1;
    if (family == AF_INET6) {
        int on = 1;
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on));
    }
    rc = bind(fd, sa, salen);
    err = errno;
    close(fd);

    if (rc == 0) return 0;
    if (err == EADDRINUSE) return 1;
    return -1;
}

/** Test whether the listener grabbed a wildcard bind despite a loopback
 * WEBP2P_BIND, which some libwebsockets versions do by ignoring info.iface.
 *
 * Call it once the context is up. It walks the local interfaces and, for each
 * routable (non-loopback, non-link-local) IPv4 or IPv6 address, tries to bind
 * the port there. If any family's bind fails with EADDRINUSE a wildcard listener
 * is holding the port. Returns 1 for a leaked wildcard bind, 0 when a routable
 * address was free (loopback-only), and -1 when nothing could be tested (no
 * routable address of either family).
 */
static int
wildcard_bind_leaked(int port)
{
    struct ifaddrs *addrs, *p;
    int result = -1;    /* nothing testable yet */

    if (getifaddrs(&addrs) != 0) return -1;
    for (p = addrs; p; p = p->ifa_next) {
        int r = -1;
        if (!p->ifa_addr) continue;
        if (p->ifa_addr->sa_family == AF_INET) {
            struct sockaddr_in sa = *(struct sockaddr_in *)p->ifa_addr;
            if ((ntohl(sa.sin_addr.s_addr) >> 24) == 127) continue; /* 127/8 */
            sa.sin_port = htons((uint16_t)port);
            r = probe_bind((struct sockaddr *)&sa, sizeof(sa), AF_INET);
        } else if (p->ifa_addr->sa_family == AF_INET6) {
            struct sockaddr_in6 sa = *(struct sockaddr_in6 *)p->ifa_addr;
            if (IN6_IS_ADDR_LOOPBACK(&sa.sin6_addr) ||
                IN6_IS_ADDR_LINKLOCAL(&sa.sin6_addr)) continue;
            sa.sin6_port = htons((uint16_t)port);
            r = probe_bind((struct sockaddr *)&sa, sizeof(sa), AF_INET6);
        } else {
            continue;
        }
        if (r == 1) { result = 1; break; }   /* a wildcard listener holds it */
        if (r == 0) result = 0;              /* at least one family is free */
        /* r == -1: inconclusive for this address; keep looking */
    }
    freeifaddrs(addrs);
    return result;
}

int
main(void)
{
    const char *origins;

    cfg.turn_secret = getenv("TURN_SECRET");
    cfg.turn_url = getenv("TURN_URL");
    cfg.turns_url = env_or("TURNS_URL", NULL);
    cfg.stun_url = env_or("STUN_URL", NULL);
    origins = getenv("ALLOW_ORIGINS");
    cfg.turn_ttl = atol(env_or("TURN_TTL", "3600"));
    cfg.bind_addr = env_or("WEBP2P_BIND", "127.0.0.1");
    cfg.port = atoi(env_or("WEBP2P_PORT", "8080"));
    cfg.require_room_key = strcmp(env_or("REQUIRE_ROOM_KEY", "0"), "0") != 0;

    if (!cfg.turn_secret || !cfg.turn_secret[0]) {
        fprintf(stderr, "error: TURN_SECRET is not set\n");
        return 1;
    }
    if (!cfg.turn_url || !cfg.turn_url[0]) {
        fprintf(stderr, "error: TURN_URL is not set\n");
        return 1;
    }
    if (!origins || !origins[0]) {
        fprintf(stderr, "error: ALLOW_ORIGINS is not set\n");
        return 1;
    }
    parse_origins(origins);
    if (cfg.origin_count == 0) {
        fprintf(stderr, "error: ALLOW_ORIGINS has no usable entries\n");
        return 1;
    }

    struct lws_context_creation_info info;
    memset(&info, 0, sizeof(info));
    info.port = cfg.port;
    info.iface = cfg.bind_addr;
    info.protocols = protocols;
    info.retry_and_idle_policy = &keepalive;

    struct lws_context *context = lws_create_context(&info);
    if (!context) {
        fprintf(stderr, "error: failed to create libwebsockets context\n");
        return 1;
    }

    /* Some libwebsockets versions ignore info.iface and bind every interface.
     * When a loopback bind was asked for, refuse to run exposed rather than
     * silently serve the plain-HTTP credential endpoint to the internet. */
    if (is_loopback_addr(cfg.bind_addr)) {
        int leaked = wildcard_bind_leaked(cfg.port);
        if (leaked == 1) {
            fprintf(stderr,
                "error: WEBP2P_BIND is %s but libwebsockets bound every "
                "interface; refusing to run exposed. Pin a libwebsockets that "
                "honors the bind, or set WEBP2P_BIND=0.0.0.0 to accept a public "
                "bind and close the port at the firewall.\n", cfg.bind_addr);
            lws_context_destroy(context);
            return 1;
        }
        if (leaked < 0)
            fprintf(stderr,
                "warning: could not verify a loopback-only bind (no routable "
                "address to test); ensure the service port is closed at the "
                "firewall.\n");
    }

    printf("webp2p signaling on %s:%d, %d allowed origin(s), room key %s\n",
           cfg.bind_addr, cfg.port, cfg.origin_count,
           cfg.require_room_key ? "required" : "optional");
    while (lws_service(context, 1000) >= 0)
        ;

    lws_context_destroy(context);
    return 0;
}
