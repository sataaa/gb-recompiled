/*
 * BGB-compatible Game Boy link cable over TCP, or (GBRT_PV_SPOKE builds) over
 * the Poke Vault host pipe: one PV_MSG_LINK_PACKET carries exactly one
 * unedited BGB packet, the host relays them in order. The BGB protocol
 * logic below (handshake, sync1/2/3, status) is shared by both transports.
 *
 * Protocol reference: https://bgb.bircd.org/bgblink.html
 * Each packet is exactly 8 bytes, little-endian:
 *   b1 cmd, b2 b3 b4 data, i1 (uint32) timestamp.
 *
 * Threading (TCP): a single background thread does blocking recv() and pushes
 * parsed packets onto a mutex-guarded queue. The platform main thread is the
 * only sender, so 8-byte packets never interleave. Over the pipe everything
 * runs on the main thread.
 *
 * Transfer rules. On hardware the Game Boy that drives the clock cannot run
 * ahead of its own transfer; these rules reproduce that, so every byte reaches
 * the peer's game exactly once and in order:
 *   1. When a master transfer has shifted out, guest code stands still inside
 *      gb_serial_link_on_serial_byte until the reply arrives. The game can
 *      neither rewrite SC nor send again with a byte in flight.
 *   2. The receiver gives its game one byte at a time, and only after the game
 *      has run as many cycles since the previous byte as the sender's did
 *      (difference of the sync1 timestamps). It never makes the sender wait
 *      more than 16 frames for that. A game that has not re-armed SC by then
 *      gets a short grace period before the byte is answered with 0xFF
 *      ("nobody listens").
 *   3. A side that waits for a reply still answers an incoming byte at once,
 *      so two clock drivers cannot block each other.
 *   4. The wait ends on the reply, on unplug, when the game has to exit, or
 *      after WAIT_LIMIT_MS. A reply that comes later is counted off and thrown
 *      away. After the limit the peer counts as absent (0xFF at once, no
 *      waiting) until it sends something.
 */

#include "serial_link.h"
#include "gbrt.h"

#ifdef GBRT_PV_SPOKE
#include "pv_spoke.h"
#else
#include "gb_socket.h"
#endif
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <system_error>
#include <thread>

#define BGB_CMD_VERSION 1
#define BGB_CMD_JOYPAD 101
#define BGB_CMD_SYNC1 104 /* master sent a byte */
#define BGB_CMD_SYNC2 105 /* slave's reply byte */
#define BGB_CMD_SYNC3 106 /* sync without data (timestamp/keepalive) */
#define BGB_CMD_STATUS 108
#define BGB_CMD_DISCONNECT 109

#define BGB_PROTO_MAJOR 1
#define BGB_PROTO_MINOR 4

/* Longest time guest code stands still for one reply. A peer answers within a
 * millisecond or two; only a suspended or hung process gets this far. */
#define WAIT_LIMIT_MS 500

/* While a link is up the runtime serves it at least this often (about 1 ms). */
#define SERVICE_CYCLES 4096u
/* Longest time a byte waits for the receiver to catch up: 16 frames, about half
 * the wait limit. The silence before the byte may be any length: both games must
 * have run equally long after it too. Their order of entering a menu depends on
 * it, and a difference of one frame can leave one of them in the menu for good. */
#define CATCH_UP_CYCLES (16u * 70224u)
/* Extra time for a game that has not re-armed SC yet. */
#define ARM_GRACE_CYCLES 4096u

/* sync2 control byte: the peer's game took the byte / nobody was listening. */
#define SYNC2_TAKEN 0x80
#define SYNC2_NOT_LISTENING 0x00

typedef struct {
    uint8_t cmd;
    uint8_t b2;
    uint8_t b3;
    uint8_t b4;
    uint32_t timestamp;
} BGBPacket;

typedef enum {
    LINK_OFF = 0,
    LINK_LISTEN,
    LINK_CONNECT,
    LINK_PIPE, /* Poke Vault host relay (GBRT_PV_SPOKE) */
} LinkMode;

static struct LinkState {
    LinkMode mode = LINK_OFF;
#ifndef GBRT_PV_SPOKE
    gb_net::Environment network;
    gb_net::Socket listen_fd = gb_net::invalid;
    std::atomic<gb_net::Socket> peer_fd{gb_net::invalid};
#endif
    char peer_ip[64]{};
    // Publishing connected also publishes peer_ip to the main thread.
    std::atomic<bool> connected{false};
    std::atomic<bool> version_ok{false};
    std::atomic<bool> peer_ready{false};
    std::atomic<bool> shutdown_requested{false};
    std::thread thread;
    std::mutex inbox_mutex;
    std::condition_variable inbox_cv;
    std::deque<BGBPacket> inbox;
    // The peer let a wait run into the limit and has sent nothing since.
    std::atomic<bool> peer_absent{false};
    // Touched only by the main thread.
    bool master_pending = false;
    bool initial_handshake_done = false;
    uint32_t nonce = 0;             // ours, for the current pipe attach
    uint32_t stale_replies = 0;     // replies still due for waits that gave up
    std::deque<BGBPacket> received; // peer bytes (sync1) not handed over yet
    bool have_previous = false;     // the two fields below are valid
    uint32_t previous_timestamp = 0; // peer timestamp of the last byte handled
    uint32_t previous_cycles = 0;    // our cycle counter at that moment
    uint32_t arrival_cycles = 0;     // our cycle counter when received.front() came
    GBSerialLinkStats stats{};
    ~LinkState() { gb_serial_link_shutdown(); }
} g;

static void link_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[LINK] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static void inbox_push(BGBPacket pkt) {
    {
        std::lock_guard<std::mutex> lock(g.inbox_mutex);
        g.inbox.push_back(pkt);
    }
    g.inbox_cv.notify_one();
}

static bool inbox_pop(BGBPacket *out) {
    std::lock_guard<std::mutex> lock(g.inbox_mutex);
    if (g.inbox.empty())
        return false;
    *out = g.inbox.front();
    g.inbox.pop_front();
    return true;
}

static void reset_transfer_state() {
    g.master_pending = false;
    g.initial_handshake_done = false;
    g.peer_absent = false;
    g.stale_replies = 0;
    g.received.clear();
    g.have_previous = false;
    g.stats = GBSerialLinkStats{};
    std::lock_guard<std::mutex> lock(g.inbox_mutex);
    g.inbox.clear();
}

static void log_stats() {
    const GBSerialLinkStats &s = g.stats;
    link_log("stats: sent=%u replies=%u received=%u taken=%u not_listening=%u overlap=%u "
             "dropped=%u stale=%u timeouts=%u ignored=%u max_wait_us=%u total_wait_ms=%u",
             s.sent, s.replies, s.received, s.taken, s.not_listening, s.overlaps, s.dropped,
             s.stale_discarded, s.timeouts, s.ignored, s.max_wait_us,
             (unsigned)(s.total_wait_us / 1000));
}

#ifndef GBRT_PV_SPOKE
static bool send_all(gb_net::Socket fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        int n = gb_net::send(fd, p + sent, len - sent);
        if (n <= 0) {
            if (n < 0 && gb_net::interrupted())
                continue;
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

static bool recv_all(gb_net::Socket fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        if (g.shutdown_requested)
            return false;
        int ready = gb_net::readable(fd, 250);
        if (ready == 0)
            continue;
        if (ready < 0) {
            if (gb_net::interrupted())
                continue;
            return false;
        }
        int n = gb_net::receive(fd, p + got, len - got);
        if (n == 0)
            return false; /* peer closed */
        if (n < 0) {
            if (gb_net::interrupted())
                continue;
            return false;
        }
        got += (size_t)n;
    }
    return true;
}

#endif

static bool send_packet(BGBPacket pkt) {
#ifndef GBRT_PV_SPOKE
    if (g.peer_fd == gb_net::invalid)
        return false;
#else
    if (g.mode != LINK_PIPE)
        return false;
#endif
    uint8_t buf[8];
    buf[0] = pkt.cmd;
    buf[1] = pkt.b2;
    buf[2] = pkt.b3;
    buf[3] = pkt.b4;
    buf[4] = (uint8_t)(pkt.timestamp & 0xFF);
    buf[5] = (uint8_t)((pkt.timestamp >> 8) & 0xFF);
    buf[6] = (uint8_t)((pkt.timestamp >> 16) & 0xFF);
    buf[7] = (uint8_t)((pkt.timestamp >> 24) & 0xFF);
#ifdef GBRT_PV_SPOKE
    return gb_pv_spoke_send_link_packet(buf);
#else
    return send_all(g.peer_fd, buf, 8);
#endif
}

#ifndef GBRT_PV_SPOKE
static bool recv_packet(gb_net::Socket fd, BGBPacket *out) {
    uint8_t buf[8];
    if (!recv_all(fd, buf, 8))
        return false;
    out->cmd = buf[0];
    out->b2 = buf[1];
    out->b3 = buf[2];
    out->b4 = buf[3];
    out->timestamp = (uint32_t)buf[4] | ((uint32_t)buf[5] << 8) | ((uint32_t)buf[6] << 16) |
                     ((uint32_t)buf[7] << 24);
    return true;
}

static void net_thread_main() {
    if (g.mode == LINK_LISTEN) {
        while (!g.shutdown_requested) {
            int ready = gb_net::readable(g.listen_fd, 250);
            if (ready == 0)
                continue;
            if (ready < 0) {
                if (gb_net::interrupted())
                    continue;
                link_log("listen wait failed: %s", gb_net::error().c_str());
                return;
            }
            sockaddr_in client{};
            gb_net::AddressLength clen = sizeof(client);
            auto peer = accept(g.listen_fd, (sockaddr *)&client, &clen);
            if (peer == gb_net::invalid) {
                if (gb_net::interrupted())
                    continue;
                link_log("accept() failed: %s", gb_net::error().c_str());
                return;
            }
            g.peer_fd = peer;
            inet_ntop(AF_INET, &client.sin_addr, g.peer_ip, sizeof(g.peer_ip));
            link_log("Peer connected from %s:%d", g.peer_ip, (int)ntohs(client.sin_port));
            break;
        }
    }
    // The worker owns its accepted socket until shutdown joins it. Even a
    // shutdown racing accept cannot leave a blocking recv or reused handle.
    if (g.shutdown_requested)
        return;
    int yes = 1;
    gb_net::option(g.peer_fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
#ifdef SO_NOSIGPIPE
    gb_net::option(g.peer_fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
    if (!gb_net::timeout(g.peer_fd, SO_SNDTIMEO, 250))
        return;
    g.connected = true;

    /* Receive loop. The main thread sends — we only consume. */
    while (!g.shutdown_requested) {
        BGBPacket pkt;
        if (!recv_packet(g.peer_fd, &pkt)) {
            if (!g.shutdown_requested) {
                link_log("Peer disconnected");
            }
            break;
        }

        if (pkt.cmd == BGB_CMD_VERSION) {
            if (pkt.b2 == BGB_PROTO_MAJOR && pkt.b3 == BGB_PROTO_MINOR) {
                g.version_ok = true;
                link_log("BGB protocol version %d.%d confirmed", (int)pkt.b2, (int)pkt.b3);
            } else {
                link_log("Unsupported peer version %d.%d (need %d.%d), disconnecting", (int)pkt.b2,
                         (int)pkt.b3, BGB_PROTO_MAJOR, BGB_PROTO_MINOR);
                break;
            }
            continue;
        }
        if (pkt.cmd == BGB_CMD_DISCONNECT) {
            link_log("Peer requested disconnect");
            break;
        }
        if (pkt.cmd == BGB_CMD_STATUS) {
            /* bit 0 = running. Treat anything with bit 0 set as ready. */
            g.peer_ready = (pkt.b2 & 0x01) != 0;
            g.peer_absent = false;
            continue;
        }
        if (pkt.cmd == BGB_CMD_SYNC1 || pkt.cmd == BGB_CMD_SYNC2 || pkt.cmd == BGB_CMD_SYNC3) {
            inbox_push(pkt);
            continue;
        }
        /* Ignore JOYPAD (101) and any unknown commands. */
    }

    {
        /* Under the lock, or a master transfer about to wait would miss it. */
        std::lock_guard<std::mutex> lock(g.inbox_mutex);
        g.connected = false;
    }
    g.inbox_cv.notify_one(); /* a waiting master transfer ends now */
    return;
}

bool gb_serial_link_start_listen(uint16_t port) {
    if (g.mode != LINK_OFF)
        return false;

    if (!g.network.start())
        return false;
    g.shutdown_requested = false;

    auto fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == gb_net::invalid) {
        link_log("socket() failed: %s", gb_net::error().c_str());
        g.network.stop();
        return false;
    }
    int yes = 1;
#ifdef _WIN32
    gb_net::option(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &yes, sizeof(yes));
#else
    gb_net::option(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        link_log("bind(:%d) failed: %s", (int)port, gb_net::error().c_str());
        gb_net::close(fd);
        g.network.stop();
        return false;
    }
    if (listen(fd, 1) < 0) {
        link_log("listen() failed: %s", gb_net::error().c_str());
        gb_net::close(fd);
        g.network.stop();
        return false;
    }

    g.listen_fd = fd;
    g.mode = LINK_LISTEN;
    link_log("Listening on TCP :%d (BGB protocol)", (int)port);

    try {
        g.thread = std::thread(net_thread_main);
    } catch (const std::system_error &error) {
        link_log("thread start failed: %s", error.what());
        gb_serial_link_shutdown();
        return false;
    }
    return true;
}

bool gb_serial_link_start_connect(const char *host, uint16_t port) {
    if (g.mode != LINK_OFF)
        return false;

    if (!g.network.start())
        return false;
    g.shutdown_requested = false;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    int err = getaddrinfo(host, port_str, &hints, &res);
    if (err != 0 || !res) {
        link_log("getaddrinfo(%s:%d) failed: %s", host, (int)port, std::to_string(err).c_str());
        g.network.stop();
        return false;
    }

    auto fd = gb_net::invalid;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd == gb_net::invalid)
            continue;
        if (connect(fd, ai->ai_addr, static_cast<gb_net::AddressLength>(ai->ai_addrlen)) == 0)
            break;
        gb_net::close(fd);
        fd = gb_net::invalid;
    }
    freeaddrinfo(res);

    if (fd == gb_net::invalid) {
        link_log("connect(%s:%d) failed: %s", host, (int)port, gb_net::error().c_str());
        g.network.stop();
        return false;
    }

    g.peer_fd = fd;
    g.mode = LINK_CONNECT;
    snprintf(g.peer_ip, sizeof(g.peer_ip), "%s", host);
    link_log("Connected to %s:%d (BGB protocol)", host, (int)port);

    try {
        g.thread = std::thread(net_thread_main);
    } catch (const std::system_error &error) {
        link_log("thread start failed: %s", error.what());
        gb_serial_link_shutdown();
        return false;
    }
    return true;
}

#endif /* !GBRT_PV_SPOKE */

void gb_serial_link_shutdown(void) {
    if (g.mode == LINK_OFF)
        return;
    g.shutdown_requested = true;
    if (g.connected)
        send_packet(BGBPacket{BGB_CMD_DISCONNECT, 0, 0, 0, 0});
    if (g.thread.joinable())
        g.thread.join();
#ifndef GBRT_PV_SPOKE
    gb_net::close(g.peer_fd.exchange(gb_net::invalid));
    gb_net::close(g.listen_fd);
    g.listen_fd = gb_net::invalid;
    g.network.stop();
#endif
    g.mode = LINK_OFF;
    g.connected = false;
    g.version_ok = false;
    g.peer_ready = false;
    if (g.stats.sent || g.stats.received)
        log_stats();
    reset_transfer_state();
    g.peer_ip[0] = '\0';
}

const char *gb_serial_link_peer_ip(void) { return g.connected ? g.peer_ip : ""; }

#ifdef GBRT_PV_SPOKE
/* Spoke builds: no TCP link, no env vars. The host attaches links at runtime. */
bool gb_serial_link_start_listen(uint16_t) { return false; }
bool gb_serial_link_start_connect(const char *, uint16_t) { return false; }
void gb_serial_link_init_from_env(void) {}
#else
void gb_serial_link_init_from_env(void) {
    const char *listen_env = getenv("GB_LINK_LISTEN");
    const char *connect_env = getenv("GB_LINK_CONNECT");

    if (listen_env && listen_env[0]) {
        unsigned port = (unsigned)strtoul(listen_env, NULL, 10);
        if (port == 0 || port > 65535) {
            link_log("GB_LINK_LISTEN: invalid port '%s'", listen_env);
            return;
        }
        gb_serial_link_start_listen((uint16_t)port);
        return;
    }

    if (connect_env && connect_env[0]) {
        /* Accept "host:port" or "host" + GB_LINK_PORT. */
        char buf[256];
        strncpy(buf, connect_env, sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';

        char *colon = strrchr(buf, ':');
        const char *host = buf;
        unsigned port = 8765; /* BGB default */
        if (colon) {
            *colon = '\0';
            port = (unsigned)strtoul(colon + 1, NULL, 10);
        } else {
            const char *port_env = getenv("GB_LINK_PORT");
            if (port_env && port_env[0]) {
                port = (unsigned)strtoul(port_env, NULL, 10);
            }
        }
        if (port == 0 || port > 65535) {
            link_log("GB_LINK_CONNECT: invalid port (%u)", port);
            return;
        }
        gb_serial_link_start_connect(host, (uint16_t)port);
    }
}
#endif /* GBRT_PV_SPOKE */

bool gb_serial_link_is_active(void) { return g.mode != LINK_OFF; }

bool gb_serial_link_is_ready(void) { return g.mode != LINK_OFF && g.connected && g.version_ok; }

static uint32_t bgb_timestamp_for(struct GBContext *ctx) {
    /* BGB timestamps are in 2 MiHz cycles; the CPU runs at ~4 MiHz. */
    return ctx ? static_cast<uint32_t>(ctx->cycles >> 1) : 0;
}

/* Cycles between two peer timestamps. They count 2 MiHz cycles of a 32-bit
 * 4 MiHz counter, so they wrap at 31 bits. */
static uint32_t timestamp_cycles(uint32_t from, uint32_t to) { return (to - from) << 1; }

static void set_service(struct GBContext *ctx, uint32_t interval) {
    if (!ctx)
        return;
    ctx->link_service_interval = interval;
    ctx->link_service_countdown = interval;
}

#ifndef GBRT_PV_SPOKE
static void send_initial_handshake(struct GBContext *ctx) {
    send_packet(BGBPacket{BGB_CMD_VERSION, BGB_PROTO_MAJOR, BGB_PROTO_MINOR, 0, 0});
    /* running, not paused, no reconnect */
    send_packet(BGBPacket{BGB_CMD_STATUS, 0x01, 0, 0, bgb_timestamp_for(ctx)});
    g.initial_handshake_done = true;
    set_service(ctx, SERVICE_CYCLES);
}
#endif

/* Our own master transfer ends with `byte`. */
static void finish_master(struct GBContext *ctx, uint8_t byte) {
    g.master_pending = false;
    if (ctx && ctx->serial_transfer.deferred)
        gb_serial_complete_transfer(ctx, byte);
}

static void answer_byte(struct GBContext *ctx, const BGBPacket &pkt, bool taken, uint8_t our_byte) {
    g.have_previous = true;
    g.previous_timestamp = pkt.timestamp;
    g.previous_cycles = ctx->cycles;
    if (taken)
        g.stats.taken++;
    else
        g.stats.not_listening++;
    send_packet(BGBPacket{BGB_CMD_SYNC2, our_byte,
                          (uint8_t)(taken ? SYNC2_TAKEN : SYNC2_NOT_LISTENING), 0,
                          bgb_timestamp_for(ctx)});
}

/* Hand received bytes to the game as far as rule 2 allows. `frozen`: guest
 * code stands still in on_serial_byte (rule 3). */
static void hand_over_bytes(struct GBContext *ctx, bool frozen) {
    while (!g.received.empty()) {
        const BGBPacket pkt = g.received.front();
        uint8_t our_byte = 0xFF;
        if (!frozen) {
            /* Cycles the game is still behind. Both counters wrap, so only the
             * difference counts. */
            const int32_t waited = (int32_t)(ctx->cycles - g.arrival_cycles);
            int32_t behind = -waited;
            if (g.have_previous) {
                behind = (int32_t)(timestamp_cycles(g.previous_timestamp, pkt.timestamp) -
                                   (ctx->cycles - g.previous_cycles));
                if (behind > (int32_t)CATCH_UP_CYCLES - waited)
                    behind = (int32_t)CATCH_UP_CYCLES - waited;
            }
            const bool armed = gb_serial_take_slave_byte(ctx, &our_byte);
            if (!armed)
                behind += (int32_t)ARM_GRACE_CYCLES;
            if (behind > 0) {
                /* Not yet: look again when the game has run that long, and
                 * every 256 cycles while it may still arm SC. */
                uint32_t next = (uint32_t)behind;
                if (!armed && next > 256u)
                    next = 256u;
                if (ctx->link_service_countdown > next)
                    ctx->link_service_countdown = next;
                return;
            }
            g.received.pop_front();
            if (armed) {
                answer_byte(ctx, pkt, true, our_byte);
                gb_serial_complete_transfer(ctx, pkt.b2);
                continue;
            }
        } else {
            g.received.pop_front();
        }
        answer_byte(ctx, pkt, false, 0xFF);
    }
}

/* Apply everything that has arrived. */
static void process_inbox(struct GBContext *ctx) {
    BGBPacket pkt;
    while (inbox_pop(&pkt)) {
        g.peer_absent = false;
        switch (pkt.cmd) {
        case BGB_CMD_SYNC1:
            g.stats.received++;
            if (!g.received.empty())
                g.stats.overlaps++;
            else
                g.arrival_cycles = ctx->cycles;
            g.received.push_back(pkt);
            break;
        case BGB_CMD_SYNC2:
        case BGB_CMD_SYNC3: {
            if (pkt.cmd == BGB_CMD_SYNC3 && pkt.b2 == 0) {
                send_packet(BGBPacket{BGB_CMD_SYNC3, 0, 0, 0, bgb_timestamp_for(ctx)}); /* keepalive */
                break;
            }
            /* The reply to our byte. sync3 with b2 = 1 is how BGB itself says
             * that its game was not listening. */
            if (g.stale_replies > 0) {
                g.stale_replies--;
                g.stats.stale_discarded++;
            } else if (g.master_pending) {
                g.stats.replies++;
                finish_master(ctx, pkt.cmd == BGB_CMD_SYNC2 ? pkt.b2 : 0xFF);
            } else {
                g.stats.dropped++;
            }
            break;
        }
        default:
            break;
        }
    }
}

/* Block until something arrives for the link, at most `wait_us`. False: the
 * game has to stop, or the connection is gone. */
static bool wait_inbound(struct GBContext *ctx, uint32_t wait_us) {
#ifdef GBRT_PV_SPOKE
    if (!gb_pv_spoke_link_poll(ctx, wait_us))
        return false;
    std::lock_guard<std::mutex> lock(g.inbox_mutex);
    return g.connected || !g.inbox.empty(); /* the peer may have said goodbye */
#else
    (void)ctx;
    std::unique_lock<std::mutex> lock(g.inbox_mutex);
    g.inbox_cv.wait_for(lock, std::chrono::microseconds(wait_us),
                        [] { return !g.inbox.empty() || !g.connected; });
    return g.connected || !g.inbox.empty();
#endif
}

void gb_serial_link_on_serial_byte(struct GBContext *ctx, uint8_t outgoing) {
    if (!gb_serial_link_is_ready() || g.peer_absent) {
        return;
    }
    if (!send_packet(BGBPacket{
            BGB_CMD_SYNC1,
            outgoing,
            0x81, /* control bits: high, no double-speed */
            0,
            bgb_timestamp_for(ctx),
        }))
        return;
    g.stats.sent++;
    ctx->serial_transfer.deferred = 1;
    g.master_pending = true;

    const uint32_t nonce = g.nonce;
    using clock = std::chrono::steady_clock;
    const clock::time_point start = clock::now();
    const clock::time_point limit = start + std::chrono::milliseconds(WAIT_LIMIT_MS);
    for (;;) {
        process_inbox(ctx);
        if (!g.master_pending)
            break; /* reply, or unplugged meanwhile */
        hand_over_bytes(ctx, true);
        const clock::time_point now = clock::now();
        if (now >= limit) {
            link_log("no reply within %d ms: the peer counts as absent", WAIT_LIMIT_MS);
            g.stats.timeouts++;
            g.stale_replies++;
            g.peer_absent = true;
            finish_master(ctx, 0xFF);
            break;
        }
        const uint32_t left_us =
            (uint32_t)std::chrono::duration_cast<std::chrono::microseconds>(limit - now).count();
        if (!wait_inbound(ctx, left_us + 1)) {
            process_inbox(ctx);
            if (g.master_pending) {
                g.stale_replies++;
                finish_master(ctx, 0xFF);
            }
            break;
        }
    }
    const uint32_t waited_us = (uint32_t)std::chrono::duration_cast<std::chrono::microseconds>(
                                   clock::now() - start)
                                   .count();
    if (nonce != g.nonce)
        return; /* unplugged and plugged in again meanwhile: not this cable's wait */
    g.stats.total_wait_us += waited_us;
    if (waited_us > g.stats.max_wait_us)
        g.stats.max_wait_us = waited_us;
}

void gb_serial_link_tick(struct GBContext *ctx) {
    if (g.mode == LINK_OFF) {
        if (ctx && ctx->link_service_interval)
            set_service(ctx, 0);
        return;
    }
#ifndef GBRT_PV_SPOKE
    /* Once the recv thread has the socket up, fire our version + status from
     * the main thread (only sender). */
    if (g.connected && !g.initial_handshake_done)
        send_initial_handshake(ctx);
#endif
    process_inbox(ctx);
    hand_over_bytes(ctx, false);
}

bool gb_serial_link_peer_waiting(void) { return !g.received.empty(); }

GBSerialLinkStats gb_serial_link_stats(void) { return g.stats; }

#ifdef GBRT_PV_SPOKE
/* ---------------------------------------------------------------------------
 * Pipe transport (Poke Vault host relay). All calls run on the platform main
 * thread, so no recv thread is involved.
 *
 * Handshake: after an attach each side sends VERSION with a fresh number in
 * the timestamp field, and answers the peer's VERSION with one STATUS that
 * repeats the peer's number. Only that STATUS opens the link. The host may
 * still deliver packets the peer sent on an earlier cable; they cannot contain
 * the new number, so they are ignored.
 * ------------------------------------------------------------------------- */

static uint32_t new_nonce() {
    static uint32_t counter = 0;
    const uint64_t t = (uint64_t)std::chrono::steady_clock::now().time_since_epoch().count();
    const uint32_t mixed = (uint32_t)((t ^ (t >> 32)) * 2654435761u) + (++counter) * 40503u;
    return mixed ? mixed : 1u;
}

/* No cable any more: a master transfer still waiting for its reply completes
 * with 0xFF, as with a physically unplugged cable. */
static void pipe_close(struct GBContext *ctx) {
    finish_master(ctx, 0xFF);
    log_stats();
    set_service(ctx, 0);
    g.mode = LINK_OFF;
    g.connected = false;
    g.version_ok = false;
    g.peer_ready = false;
    reset_transfer_state();
    g.peer_ip[0] = '\0';
}

void gb_serial_link_pipe_attach(struct GBContext *ctx, int role) {
    if (g.mode != LINK_OFF && g.mode != LINK_PIPE)
        return;
    if (g.mode == LINK_PIPE)
        pipe_close(ctx); /* re-attach */
    reset_transfer_state();
    g.mode = LINK_PIPE;
    g.shutdown_requested = false;
    g.connected = true;
    g.nonce = new_nonce();
    snprintf(g.peer_ip, sizeof(g.peer_ip), "pokevault-host");
    set_service(ctx, SERVICE_CYCLES);
    link_log("Link attached by host (role %c)", role == 0 ? 'A' : 'B');
    send_packet(BGBPacket{BGB_CMD_VERSION, BGB_PROTO_MAJOR, BGB_PROTO_MINOR, 0, g.nonce});
    g.initial_handshake_done = true;
}

void gb_serial_link_pipe_detach(struct GBContext *ctx) {
    if (g.mode != LINK_PIPE)
        return;
    pipe_close(ctx);
    link_log("Link detached by host");
}

bool gb_serial_link_pipe_attached(void) { return g.mode == LINK_PIPE; }

void gb_serial_link_pipe_receive(const uint8_t packet[8]) {
    if (g.mode != LINK_PIPE || !g.connected)
        return;
    BGBPacket pkt;
    pkt.cmd = packet[0];
    pkt.b2 = packet[1];
    pkt.b3 = packet[2];
    pkt.b4 = packet[3];
    pkt.timestamp = (uint32_t)packet[4] | ((uint32_t)packet[5] << 8) | ((uint32_t)packet[6] << 16) |
                    ((uint32_t)packet[7] << 24);

    if (pkt.cmd == BGB_CMD_VERSION) {
        if (pkt.b2 != BGB_PROTO_MAJOR || pkt.b3 != BGB_PROTO_MINOR) {
            link_log("Unsupported peer version %d.%d (need %d.%d)", (int)pkt.b2, (int)pkt.b3,
                     BGB_PROTO_MAJOR, BGB_PROTO_MINOR);
            g.connected = false;
            return;
        }
        /* running, not paused, no reconnect; repeats the peer's number */
        send_packet(BGBPacket{BGB_CMD_STATUS, 0x01, 0, 0, pkt.timestamp});
        return;
    }
    if (pkt.cmd == BGB_CMD_STATUS && pkt.timestamp == g.nonce && !g.version_ok) {
        g.version_ok = true;
        g.peer_ready = (pkt.b2 & 0x01) != 0;
        link_log("BGB protocol version %d.%d confirmed", BGB_PROTO_MAJOR, BGB_PROTO_MINOR);
        return;
    }
    if (!g.version_ok) {
        g.stats.ignored++; /* from an earlier cable */
        return;
    }
    g.peer_absent = false;
    if (pkt.cmd == BGB_CMD_DISCONNECT) {
        link_log("Peer requested disconnect");
        g.connected = false;
        g.version_ok = false;
        return;
    }
    /* JOYPAD and unknown commands are ignored, as over TCP */
    if (pkt.cmd == BGB_CMD_SYNC1 || pkt.cmd == BGB_CMD_SYNC2 || pkt.cmd == BGB_CMD_SYNC3)
        inbox_push(pkt);
}
#endif /* GBRT_PV_SPOKE */
