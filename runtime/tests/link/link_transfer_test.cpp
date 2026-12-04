// Link cable transfer test (Linux). Two game processes and a relay process.
//
// Each game process runs the real serial_link.cpp (pipe transport) and the real
// serial registers of gbrt.c under a small model of how the Gen 1 games use
// them: the serial interrupt with its one-byte lag, the once-per-frame SC
// rewrite while two players synchronise, and the three data blocks that follow.
// Wall-clock speed, stalls and packet delays are random. Every received block is
// compared with what the other side sent, and the relay checks that a side never
// has two bytes in flight.
//
//   link_transfer_test blocks  <bytes per side> [seed] [speed, default 1]
//   link_transfer_test unplug  <repetitions>    [seed] [speed]
//   link_transfer_test stall   <repetitions>    [seed] [speed]
//   link_transfer_test clocks  <bytes per side> [seed] [speed]
#include "gbrt.h"
#include "serial_link.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

using Clock = std::chrono::steady_clock;
using std::chrono::microseconds;
using std::chrono::milliseconds;

namespace {

constexpr uint32_t kFrame = 70224;
// Guest time per wall-clock time. The games themselves allow only for skew of a
// few frames while they meet, so a high speed on a busy machine fails the games'
// own protocol and says nothing about the transfers.
double speed = 1.0;
enum : uint8_t { MSG_ATTACH, MSG_DETACH, MSG_PACKET, MSG_ROUND, MSG_EXIT };
enum : uint32_t { MODE_BLOCKS, MODE_CLOCKS, MODE_DEAF };

struct Msg {
    uint8_t type = 0;
    uint8_t packet[8] = {};
    uint32_t round = 0;
    uint32_t mode = 0;
};

// Results both games write for the relay process.
struct SideResult {
    std::atomic<uint32_t> finished_round;
    std::atomic<uint32_t> aborted_round;
    std::atomic<uint64_t> bytes;
    std::atomic<uint32_t> errors;
    std::atomic<uint32_t> longest_pause_us; // guest code stood still, wall clock
    std::atomic<uint32_t> timeouts; // the game that follows the clock gave up on a byte
    char first_error[200];
};
struct Shared {
    SideResult side[2];
};
Shared *shared;

// --- one game process --------------------------------------------------------

struct Stop {};       // the test is over
struct Unplugged {};  // the cable was pulled during a round

int sock = -1;
std::mutex queue_mutex;
std::condition_variable queue_cv;
std::deque<Msg> queue;
bool socket_closed = false;
bool detached_seen = false;
int my_side = 0;
GBContext *ctx = nullptr;
std::mt19937 rng;
uint32_t next_round = 0, round_mode = 0;
bool round_due = false, exit_due = false;

void reader_main() {
    Msg m;
    for (;;) {
        const ssize_t n = recv(sock, &m, sizeof(m), 0);
        std::lock_guard<std::mutex> lock(queue_mutex);
        if (n != (ssize_t)sizeof(m)) {
            socket_closed = true;
            queue_cv.notify_one();
            return;
        }
        queue.push_back(m);
        queue_cv.notify_one();
    }
}

} // namespace

// What platform_sdl.cpp provides: nothing is pressed.
uint8_t g_joypad_buttons = 0xFF;
uint8_t g_joypad_dpad = 0xFF;

// What pv_spoke.cpp provides in a real game.
extern "C" bool gb_pv_spoke_send_link_packet(const uint8_t packet[8]) {
    Msg m;
    m.type = MSG_PACKET;
    memcpy(m.packet, packet, 8);
    return send(sock, &m, sizeof(m), MSG_NOSIGNAL) == (ssize_t)sizeof(m);
}

extern "C" bool gb_pv_spoke_link_poll(GBContext *c, uint32_t wait_us) {
    std::vector<Msg> batch;
    bool stop = false;
    auto look = [&] {
        for (auto it = queue.begin(); it != queue.end();) {
            if (it->type == MSG_ATTACH || it->type == MSG_DETACH || it->type == MSG_PACKET) {
                batch.push_back(*it);
                it = queue.erase(it);
            } else {
                stop = stop || it->type == MSG_EXIT;
                ++it;
            }
        }
        stop = stop || socket_closed;
        return stop || !batch.empty();
    };
    {
        std::unique_lock<std::mutex> lock(queue_mutex);
        if (wait_us == 0)
            look();
        else
            queue_cv.wait_for(lock, microseconds(wait_us), look);
    }
    for (const Msg &m : batch) {
        if (m.type == MSG_ATTACH)
            gb_serial_link_pipe_attach(c, my_side);
        else if (m.type == MSG_DETACH) {
            gb_serial_link_pipe_detach(c);
            detached_seen = true;
        } else
            gb_serial_link_pipe_receive(m.packet);
    }
    return !stop;
}

namespace {

// --- guest model ---------------------------------------------------------------

// hSerialReceiveData, hSerialSendData, hSerialReceivedNewData
uint8_t h_receive = 0, h_send = 0xFE, h_new = 0;
uint32_t frame_start = 0;
uint32_t paced_until = 0;
Clock::time_point pace_target;

bool master() { return my_side == 0; }

void fail(const std::string &what) {
    SideResult &r = shared->side[my_side];
    if (r.errors++ == 0)
        snprintf(r.first_error, sizeof(r.first_error), "%s", what.c_str());
}

void maybe_stall() {
    if (rng() % 4000 == 0)
        usleep(rng() % 20000);
}

void advance_target(uint32_t cycles) {
    pace_target += std::chrono::nanoseconds((int64_t)(cycles / 4194304.0 / speed * 1e9));
    if (Clock::now() > pace_target + milliseconds(50))
        pace_target = Clock::now();
}

#ifdef GBRT_HAS_LINK_SERVICE
void on_link_service(GBContext *c) {
    gb_pv_spoke_link_poll(c, 0);
    gb_serial_link_tick(c);
    maybe_stall();
    advance_target(c->cycles - paced_until);
    paced_until = c->cycles;
    for (;;) {
        const auto now = Clock::now();
        if (now >= pace_target || !gb_serial_link_is_active() || gb_serial_link_peer_waiting())
            break;
        if (!gb_pv_spoke_link_poll(
                c, (uint32_t)std::chrono::duration_cast<microseconds>(pace_target - now).count() + 1))
            break;
        gb_serial_link_tick(c);
    }
}
#endif

// What the platform does at the end of each frame.
void frame_end() {
    gb_serial_link_tick(ctx);
    gb_pv_spoke_link_poll(ctx, 0);
    {
        std::lock_guard<std::mutex> lock(queue_mutex);
        while (!queue.empty() && (queue.front().type == MSG_ROUND || queue.front().type == MSG_EXIT)) {
            if (queue.front().type == MSG_EXIT)
                exit_due = true;
            else {
                round_due = true;
                next_round = queue.front().round;
                round_mode = queue.front().mode;
            }
            queue.pop_front();
        }
        if (socket_closed)
            exit_due = true;
    }
    maybe_stall();
    advance_target(ctx->cycles - paced_until);
    paced_until = ctx->cycles;
    std::this_thread::sleep_until(pace_target);
    if (exit_due)
        throw Stop{};
}

void serial_interrupt() {
    ctx->io[0x0F] &= (uint8_t)~0x08;
    gb_tick(ctx, 60);
    h_receive = gb_read8(ctx, 0xFF01);
    gb_write8(ctx, 0xFF01, h_send);
    gb_tick(ctx, 40);
    if (!master() && round_mode == MODE_BLOCKS)
        gb_write8(ctx, 0xFF02, 0x80);
    h_new = 1;
    h_send = 0xFE;
    gb_tick(ctx, 60);
}

void step(uint32_t cycles) {
    while (cycles > 0) {
        const uint32_t n = cycles < 12 ? cycles : 12;
        const Clock::time_point begin = Clock::now();
        gb_tick(ctx, n);
        const uint32_t us = (uint32_t)std::chrono::duration_cast<microseconds>(Clock::now() - begin).count();
        if (us > shared->side[my_side].longest_pause_us)
            shared->side[my_side].longest_pause_us = us;
        cycles -= n;
        if (ctx->io[0x0F] & 0x08)
            serial_interrupt();
        if (ctx->cycles - frame_start >= kFrame) {
            frame_start += kFrame;
            frame_end();
        }
        if (detached_seen)
            throw Unplugged{};
    }
}

void delay_frame() {
    const uint32_t f = frame_start;
    while (frame_start == f)
        step(12);
}
void delay_frames(int n) {
    while (n--)
        delay_frame();
}

void start_master() { gb_write8(ctx, 0xFF02, 0x81); }

uint8_t exchange_byte() {
    const uint32_t start = ctx->cycles;
    h_new = 0;
    if (master())
        start_master();
    while (!h_new) {
        step(44);
        // wLinkByteTimeout: the game that follows the clock goes on with the old
        // byte, because it may have started the block a byte or two later. It is
        // about half a second of guest time.
        if (!master() && ctx->cycles - start > 0x5000u * 100u) {
            shared->side[my_side].timeouts++;
            break;
        }
        if (ctx->cycles - start > 600 * kFrame) {
            fail("no byte for 10 guest seconds in round " + std::to_string(next_round));
            throw Unplugged{};
        }
    }
    h_new = 0;
    shared->side[my_side].bytes++;
    return h_receive;
}

void exchange_bytes(const std::vector<uint8_t> &out, std::vector<uint8_t> &in, size_t count) {
    in.assign(count, 0);
    bool ignoring = true;
    size_t i = 0;
    while (i < count) {
        h_send = out[i];
        step(60);
        const uint8_t b = exchange_byte();
        step(48 * 16);
        if (ignoring) {
            if (b == 0xFD)
                ignoring = false;
            continue;
        }
        in[i++] = b;
        step(80);
    }
}

// Serial_ExchangeNybble: in clock-driving games it rewrites SC every frame
// without looking whether the last transfer is done.
uint8_t nybble_received;
void take_nybble() {
    if ((h_receive & 0xF0) == 0x60) {
        nybble_received = h_receive & 0x0F;
        h_receive = 0;
    }
}
void exchange_nybble(uint8_t value) {
    take_nybble();
    h_send = (uint8_t)(0x60 + value);
    if (master()) {
        start_master();
        take_nybble();
    }
}

void sync_nybble(uint8_t mine, uint8_t expected) {
    nybble_received = 0xFF;
    int frames = 0;
    do {
        exchange_nybble(mine);
        delay_frame();
        if (++frames > 3000) {
            fail("the players never met in round " + std::to_string(next_round));
            throw Unplugged{};
        }
    } while (nybble_received == 0xFF);
    if (nybble_received != expected)
        fail("wrong menu value in round " + std::to_string(next_round));
    for (int i = 0; i < 10; i++) {
        delay_frame();
        exchange_nybble(mine);
    }
    for (int i = 0; i < 10; i++) {
        delay_frame();
        h_send = 0;
        if (master())
            start_master();
    }
}

std::vector<uint8_t> make_block(uint32_t round, int side, int block, size_t preamble, size_t size, size_t tail) {
    std::mt19937 r(round * 16u + (uint32_t)side * 4u + (uint32_t)block + 77u);
    std::vector<uint8_t> v(preamble, 0xFD);
    for (size_t i = 0; i < size; i++) {
        // Long runs of zeros like the empty party slots, else anything but the
        // two reserved values.
        uint8_t b = (i / 44) % 3 == 1 ? 0 : (uint8_t)(r() & 0xFF);
        if (b == 0xFD || b == 0xFE)
            b = 0xFF;
        if (i == 0 && b == 0)
            b = 0x91;
        v.push_back(b);
    }
    v.insert(v.end(), tail, 0);
    return v;
}

void check_block(uint32_t round, int block, size_t preamble, size_t size, const std::vector<uint8_t> &in) {
    const std::vector<uint8_t> sent = make_block(round, 1 - my_side, block, preamble, size, 3);
    size_t i = 0;
    while (i < in.size() && (in[i] == 0 || in[i] == 0xFD || in[i] == 0xFE))
        i++;
    for (size_t k = 0; k < size; k++, i++) {
        while (i < in.size() && in[i] == 0xFE)
            i++;
        if (i >= in.size() || in[i] != sent[preamble + k]) {
            fail("round " + std::to_string(round) + " block " + std::to_string(block) + ": byte " +
                 std::to_string(k) + " is wrong, " + std::to_string(shared->side[1].timeouts.load()) +
                 " timeouts so far");
            return;
        }
    }
}

void connect_game() {
    h_receive = 0;
    h_send = 0xFE;
    h_new = 0;
    ctx->io[0x0F] &= (uint8_t)~0x08;
    gb_write8(ctx, 0xFF01, 0xFE);
    gb_write8(ctx, 0xFF02, master() ? 0x01 : 0x80);
}

void play_round() {
    const uint32_t round = next_round;
    connect_game();
    delay_frames((int)(rng() % 17));
    sync_nybble((uint8_t)((round + (uint32_t)my_side) & 7), (uint8_t)((round + 1u - (uint32_t)my_side) & 7));
    if (master()) {
        delay_frames(3);
        h_send = 0;
        start_master();
        delay_frame();
        h_send = 0;
        start_master();
    }
    delay_frames(3);
    const size_t sizes[3][2] = {{7, 10}, {6, 415}, {3, 194}};
    for (int block = 0; block < 3; block++) {
        std::vector<uint8_t> out = make_block(round, my_side, block, sizes[block][0], sizes[block][1], 3), in;
        exchange_bytes(out, in, out.size());
        check_block(round, block, sizes[block][0], sizes[block][1], in);
    }
}

// Both sides drive the clock (clocks), or the other side does not listen (deaf).
void play_master_bytes() {
    connect_game();
    if (round_mode == MODE_DEAF)
        gb_write8(ctx, 0xFF02, 0x00);
    for (int i = 0; i < 500; i++) {
        if (round_mode == MODE_CLOCKS || master()) {
            h_new = 0;
            gb_write8(ctx, 0xFF01, 0x55);
            start_master();
            const uint32_t start = ctx->cycles;
            while (!h_new && ctx->cycles - start < 20 * kFrame)
                step(44);
            if (!h_new || h_receive != 0xFF)
                fail("a byte nobody listened to was not answered with 0xFF");
            shared->side[my_side].bytes++;
        }
        step(rng() % 3000);
    }
}

int game_main(int side, int fd, uint32_t seed) {
    my_side = side;
    sock = fd;
    rng.seed(seed * 2u + (uint32_t)side);
    std::thread(reader_main).detach();
    ctx = gb_context_create(nullptr);
    static std::vector<uint8_t> rom(0x8000, 0);
    gb_context_load_rom(ctx, rom.data(), rom.size());
    GBPlatformCallbacks callbacks{};
    callbacks.on_serial_byte = gb_serial_link_on_serial_byte;
#ifdef GBRT_HAS_LINK_SERVICE
    callbacks.on_link_service = on_link_service;
#endif
    gb_set_platform_callbacks(ctx, &callbacks);
    gb_write8(ctx, 0xFF40, 0x00); // LCD off: nothing to draw
    ctx->io[0x80] = 0;
    ctx->io[0x0F] = 0;
    frame_start = paced_until = ctx->cycles;
    pace_target = Clock::now();
    uint32_t played = 0;
    try {
        for (;;) {
            try {
                delay_frame();
                if (!round_due || !gb_serial_link_is_ready())
                    continue;
                round_due = false;
                played = next_round;
                if (round_mode == MODE_BLOCKS)
                    play_round();
                else
                    play_master_bytes();
                shared->side[side].finished_round = played;
            } catch (const Unplugged &) {
                if (detached_seen) {
                    // A round this side has not begun yet ends with the cable too: the
                    // next one is only announced when both sides have left this one.
                    std::lock_guard<std::mutex> lock(queue_mutex);
                    for (auto it = queue.begin(); it != queue.end();) {
                        if (it->type != MSG_ROUND) {
                            ++it;
                            continue;
                        }
                        round_due = true;
                        next_round = it->round;
                        it = queue.erase(it);
                    }
                    if (round_due)
                        played = next_round;
                    round_due = false;
                    connect_game(); // forget its last byte: the other side may start the next round first
                    shared->side[side].aborted_round = played;
                }
                detached_seen = false;
            }
        }
    } catch (const Stop &) {
    }
    _exit(0);
}

// --- relay process --------------------------------------------------------------

struct Relay {
    int fd[2] = {-1, -1};
    pid_t pid[2] = {0, 0};
    std::mutex mutex;
    bool plugged = false;
    bool waiting[2] = {false, false}; // a byte of this side is unanswered
    bool strict = true;               // count overlapping bytes as errors
    uint64_t sync1 = 0, sync2 = 0, overlaps = 0, unmatched = 0, other = 0, not_listening = 0;
    std::atomic<bool> closing{false};

    void send_to(int side, Msg m) { send(fd[side], &m, sizeof(m), MSG_NOSIGNAL); }
    void plug() {
        std::lock_guard<std::mutex> lock(mutex);
        Msg m;
        m.type = MSG_ATTACH;
        send_to(0, m);
        send_to(1, m);
        waiting[0] = waiting[1] = false;
        plugged = true;
    }
    void pull() {
        std::lock_guard<std::mutex> lock(mutex);
        plugged = false;
        Msg m;
        m.type = MSG_DETACH;
        send_to(0, m);
        send_to(1, m);
    }
    void round(uint32_t number, uint32_t mode) {
        Msg m;
        m.type = MSG_ROUND;
        m.round = number;
        m.mode = mode;
        send_to(0, m);
        send_to(1, m);
    }
    void forward(int from, uint32_t seed) {
        std::mt19937 r(seed + 1000u + (uint32_t)from);
        Msg m;
        while (recv(fd[from], &m, sizeof(m), 0) == (ssize_t)sizeof(m)) {
            if (r() % 100 == 0)
                usleep(r() % 2000);
            std::lock_guard<std::mutex> lock(mutex);
            if (!plugged)
                continue;
            if (m.packet[0] == 104) {
                sync1++;
                if (waiting[from])
                    overlaps++;
                waiting[from] = true;
            } else if (m.packet[0] == 105) {
                sync2++;
                if (!waiting[1 - from])
                    unmatched++;
                waiting[1 - from] = false;
                if (m.packet[2] == 0)
                    not_listening++;
            } else {
                other++;
            }
            send_to(1 - from, m);
        }
    }
};

Relay relay;

bool wait_for(uint32_t round, bool finished, int timeout_ms) {
    const auto end = Clock::now() + milliseconds(timeout_ms);
    while (Clock::now() < end) {
        bool all = true;
        for (int s = 0; s < 2; s++) {
            const SideResult &r = shared->side[s];
            all = all && (finished ? r.finished_round == round : (r.finished_round == round || r.aborted_round == round));
            if (r.errors)
                return false;
        }
        if (all)
            return true;
        usleep(500);
    }
    return false;
}

int run(const std::string &mode, uint64_t count, uint32_t seed) {
    std::mt19937 r(seed + 5000u);
    uint32_t round = 0, waits = 0;
    bool ok = true;
    relay.plug();
    const auto begin = Clock::now();
    if (mode == "blocks") {
        while (ok && (shared->side[0].bytes < count || shared->side[1].bytes < count)) {
            relay.round(++round, MODE_BLOCKS);
            ok = wait_for(round, true, 60000);
        }
        ok = ok && relay.overlaps == 0 && relay.unmatched == 0;
    } else if (mode == "unplug") {
        for (uint64_t i = 0; ok && i < count; i++) {
            relay.round(++round, MODE_BLOCKS);
            usleep(r() % 250000);
            relay.pull();
            if (r() % 2) {
                ok = wait_for(round, false, 10000);
                relay.plug();
            } else {
                relay.plug(); // within the same frame
                ok = wait_for(round, false, 10000);
            }
            if (!ok)
                printf("the games did not notice the pull\n");
            if (ok) {
                relay.round(++round, MODE_BLOCKS);
                ok = wait_for(round, true, 60000);
            }
            waits++;
        }
    } else if (mode == "stall") {
        for (uint64_t i = 0; ok && i < count; i++) {
            relay.round(++round, MODE_BLOCKS);
            usleep(50000 + r() % 100000);
            shared->side[0].longest_pause_us = 0;
            kill(relay.pid[1], SIGSTOP);
            usleep(1500000);
            const uint32_t longest = shared->side[0].longest_pause_us;
            kill(relay.pid[1], SIGCONT);
            if (longest > 650000 || longest < 450000) {
                printf("the clock driver stood still for %u us\n", longest);
                ok = false;
            }
            usleep(100000);
            relay.pull();
            usleep(500000); // both have left the round; what it received is not defined
            for (int s = 0; s < 2; s++)
                shared->side[s].errors = 0;
            relay.plug();
            relay.round(++round, MODE_BLOCKS);
            ok = ok && wait_for(round, true, 60000);
            waits++;
        }
    } else if (mode == "clocks") {
        while (ok && shared->side[0].bytes < count) {
            relay.round(++round, round % 2 ? MODE_DEAF : MODE_CLOCKS);
            ok = wait_for(round, true, 60000);
        }
        ok = ok && shared->side[0].longest_pause_us < 450000;
    } else {
        fprintf(stderr, "unknown mode %s\n", mode.c_str());
        return 2;
    }
    const double seconds = std::chrono::duration<double>(Clock::now() - begin).count();
    Msg m;
    m.type = MSG_EXIT;
    relay.send_to(0, m);
    relay.send_to(1, m);
    printf("%s %s seed=%u rounds=%u bytes=%llu/%llu sync1=%llu sync2=%llu overlaps=%llu unmatched=%llu "
           "not_listening=%llu other=%llu longest_pause_us=%u/%u follower_timeouts=%u cases=%u %.0fs\n",
           ok ? "PASS" : "FAIL", mode.c_str(), seed, round, (unsigned long long)shared->side[0].bytes,
           (unsigned long long)shared->side[1].bytes, (unsigned long long)relay.sync1,
           (unsigned long long)relay.sync2, (unsigned long long)relay.overlaps,
           (unsigned long long)relay.unmatched, (unsigned long long)relay.not_listening,
           (unsigned long long)relay.other, shared->side[0].longest_pause_us.load(),
           shared->side[1].longest_pause_us.load(), shared->side[1].timeouts.load(), waits, seconds);
    for (int s = 0; s < 2; s++)
        if (shared->side[s].errors)
            printf("  side %c: %u errors, first: %s\n", 'A' + s, shared->side[s].errors.load(),
                   shared->side[s].first_error);
    return ok ? 0 : 1;
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s blocks|unplug|stall|clocks <count> [seed] [speed]\n", argv[0]);
        return 2;
    }
    const uint32_t seed = argc > 3 ? (uint32_t)strtoul(argv[3], nullptr, 10) : 1u;
    if (argc > 4)
        speed = strtod(argv[4], nullptr);
    if (!(speed > 0))
        return 2;
    shared = new (mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0)) Shared{};
    for (int s = 0; s < 2; s++) {
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) != 0)
            return 2;
        const pid_t pid = fork();
        if (pid == 0) {
            close(pair[0]);
            if (s == 1)
                close(relay.fd[0]);
            if (!getenv("LINK_TEST_LOG") && !freopen("/dev/null", "w", stderr))
                _exit(2);
            return game_main(s, pair[1], seed);
        }
        close(pair[1]);
        relay.fd[s] = pair[0];
        relay.pid[s] = pid;
    }
    std::thread a([&] { relay.forward(0, seed); });
    std::thread b([&] { relay.forward(1, seed); });
    const int rc = run(argv[1], strtoull(argv[2], nullptr, 10), seed);
    fflush(stdout);
    usleep(100000);
    for (int s = 0; s < 2; s++) {
        kill(relay.pid[s], SIGKILL);
        waitpid(relay.pid[s], nullptr, 0);
    }
    a.join();
    b.join();
    return rc;
}
