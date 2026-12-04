/*
 * Poke Vault spoke adapter. See pv_spoke.h and pvproto.h.
 *
 * Windows only: named pipe (overlapped, so the reader thread's pending read
 * never blocks a writer on another thread), page-file-backed frame mapping and
 * a frame-ready event, all created by the host before it spawns us.
 */
#if defined(_WIN32) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0A00 /* Windows 10: CancelIoEx, GetTickCount64; before any header */
#endif
#include "pv_spoke.h"

#include "gbrt.h"
#include "platform_sdl.h"
#include "pvproto.h"
#include "serial_link.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <thread>
#include <vector>

#define PV_LOG(...)                       \
    do {                                  \
        fprintf(stderr, "[PV] ");         \
        fprintf(stderr, __VA_ARGS__);     \
        fprintf(stderr, "\n");            \
    } while (0)

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>

namespace {

struct Message {
    uint16_t type = 0;
    uint16_t flags = 0;
    std::vector<uint8_t> payload;
};

struct SpokeState {
    bool active = false;
    std::string instance_id;
    std::string game_id;

    HANDLE pipe = INVALID_HANDLE_VALUE;
    HANDLE mapping = NULL;
    void* frame_view = NULL;
    HANDLE frame_event = NULL;
    HANDLE write_event = NULL;
    HANDLE read_event = NULL;
    HANDLE stop_event = NULL; /* manual reset; cancels the reader's wait */

    std::mutex write_mutex;
    std::mutex queue_mutex;
    std::condition_variable queue_cv;
    std::deque<Message> queue;

    std::atomic<bool> pipe_closed{false};
    std::atomic<bool> stopping{false};
    std::atomic<uint64_t> last_sequence{0};
    std::thread reader;
    std::thread heartbeat;
    std::mutex hb_mutex;
    std::condition_variable hb_cv;
    ULONGLONG start_ticks = 0;

    bool frame_initialised = false;
    bool link_attached = false;
    int exit_code = PV_EXIT_OK;
};

SpokeState g;

std::string win_error(DWORD code) {
    char buf[256] = {0};
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, code, 0,
                             buf, (DWORD)sizeof(buf), NULL);
    while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n')) buf[--n] = '\0';
    return std::string(buf) + " (" + std::to_string((unsigned long)code) + ")";
}

/* A host that stops reading must not freeze the heartbeat or main thread:
 * each write gets this long, then the pipe counts as lost (PV_EXIT_HOST_LOST). */
const DWORD kWriteTimeoutMs = 1000;

/* Overlapped exact-length write, bounded by kWriteTimeoutMs and stop_event.
 * Caller holds write_mutex. */
bool pipe_write_all(const uint8_t* data, size_t len) {
    size_t done = 0;
    while (done < len) {
        OVERLAPPED ov = {};
        ov.hEvent = g.write_event;
        ResetEvent(g.write_event);
        DWORD chunk = (DWORD)((len - done) > 0x10000 ? 0x10000 : (len - done));
        DWORD written = 0;
        if (!WriteFile(g.pipe, data + done, chunk, NULL, &ov)) {
            DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                g.pipe_closed = true;
                return false;
            }
            HANDLE waits[2] = {g.write_event, g.stop_event};
            if (WaitForMultipleObjects(2, waits, FALSE, kWriteTimeoutMs) != WAIT_OBJECT_0) {
                CancelIoEx(g.pipe, &ov);
                GetOverlappedResult(g.pipe, &ov, &written, TRUE); /* wait for the cancelled I/O */
                if (!g.stopping) PV_LOG("pipe write timed out; host not reading");
                g.pipe_closed = true;
                return false;
            }
        }
        if (!GetOverlappedResult(g.pipe, &ov, &written, TRUE) || written == 0) {
            g.pipe_closed = true;
            return false;
        }
        done += written;
    }
    return true;
}

/* Overlapped exact-length read; gives up when stop_event is set or after
 * timeout_ms (INFINITE allowed). */
bool pipe_read_all(uint8_t* data, size_t len, DWORD timeout_ms) {
    size_t done = 0;
    while (done < len) {
        OVERLAPPED ov = {};
        ov.hEvent = g.read_event;
        ResetEvent(g.read_event);
        DWORD got = 0;
        if (!ReadFile(g.pipe, data + done, (DWORD)(len - done), NULL, &ov)) {
            DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) return false;
            HANDLE waits[2] = {g.read_event, g.stop_event};
            DWORD w = WaitForMultipleObjects(2, waits, FALSE, timeout_ms);
            if (w != WAIT_OBJECT_0) {
                CancelIoEx(g.pipe, &ov);
                GetOverlappedResult(g.pipe, &ov, &got, TRUE);
                return false;
            }
        }
        if (!GetOverlappedResult(g.pipe, &ov, &got, TRUE) || got == 0) return false;
        done += got;
    }
    return true;
}

bool send_msg(uint16_t type, uint16_t flags, const void* payload, size_t len, const void* tail = NULL,
              size_t tail_len = 0) {
    if (g.pipe == INVALID_HANDLE_VALUE || g.pipe_closed) return false;
    std::vector<uint8_t> buf(PV_MSG_HEADER_SIZE + len + tail_len);
    pv_encode_header(buf.data(), (uint32_t)(len + tail_len), type, flags);
    if (len) memcpy(buf.data() + PV_MSG_HEADER_SIZE, payload, len);
    if (tail_len) memcpy(buf.data() + PV_MSG_HEADER_SIZE + len, tail, tail_len);
    std::lock_guard<std::mutex> lock(g.write_mutex);
    return pipe_write_all(buf.data(), buf.size());
}

bool read_msg(Message* out, DWORD timeout_ms) {
    uint8_t hdr[PV_MSG_HEADER_SIZE];
    if (!pipe_read_all(hdr, sizeof(hdr), timeout_ms)) return false;
    PvMsgHeader h = pv_decode_header(hdr);
    if (h.length > PV_MSG_MAX_PAYLOAD) {
        PV_LOG("inbound message type 0x%04X too long (%u bytes)", (unsigned)h.type, (unsigned)h.length);
        return false;
    }
    out->type = h.type;
    out->flags = h.flags;
    out->payload.assign(h.length, 0);
    if (h.length && !pipe_read_all(out->payload.data(), h.length, timeout_ms)) return false;
    return true;
}

void reader_main() {
    while (!g.stopping) {
        Message m;
        if (!read_msg(&m, INFINITE)) {
            if (!g.stopping) PV_LOG("pipe closed by host");
            {
                std::lock_guard<std::mutex> lock(g.queue_mutex);
                g.pipe_closed = true;
            }
            g.queue_cv.notify_one();
            break;
        }
        {
            std::lock_guard<std::mutex> lock(g.queue_mutex);
            g.queue.push_back(std::move(m));
        }
        g.queue_cv.notify_one();
    }
}

void heartbeat_main() {
    std::unique_lock<std::mutex> lock(g.hb_mutex);
    while (!g.stopping && !g.pipe_closed) {
        PvHeartbeat hb = {};
        hb.frame_sequence = g.last_sequence.load();
        hb.uptime_ms = (uint32_t)(GetTickCount64() - g.start_ticks);
        lock.unlock();
        send_msg(PV_MSG_HEARTBEAT, 0, &hb, sizeof(hb));
        lock.lock();
        g.hb_cv.wait_for(lock, std::chrono::milliseconds(1000), [] { return g.stopping.load(); });
    }
}

bool payload_is(const Message& m, size_t size) {
    if (m.payload.size() >= size) return true;
    gb_pv_spoke_send_error(PV_ERR_BAD_MESSAGE, false, "message 0x%04X payload too short (%zu < %zu)",
                           (unsigned)m.type, m.payload.size(), size);
    return false;
}

/* Debug memory helpers. PV_MEM_BUS covers WRAM and HRAM only (no side effects). */
uint8_t* debug_mem_ptr(GBContext* ctx, uint32_t region, uint32_t address, uint32_t length) {
    if (!ctx || length == 0 || length > PV_DEBUG_RAM_MAX) return NULL;
    if (region == PV_MEM_CART_RAM) {
        if (!ctx->eram || (uint64_t)address + length > ctx->eram_size) return NULL;
        return ctx->eram + address;
    }
    if (region != PV_MEM_BUS) return NULL;
    uint64_t end = (uint64_t)address + length;
    if (address >= 0xC000 && end <= 0xD000) return ctx->wram + (address - 0xC000);
    if (address >= 0xD000 && end <= 0xE000) {
        unsigned bank = ctx->wram_bank ? ctx->wram_bank : 1;
        return ctx->wram + bank * 0x1000u + (address - 0xD000);
    }
    if (address >= 0xFF80 && end <= 0xFFFF) return ctx->hram + (address - 0xFF80);
    return NULL;
}

bool flush_saves(GBContext* ctx, uint32_t* status) {
    *status = PV_ERR_NONE;
    if (!ctx || !ctx->eram || ctx->eram_size == 0) return true; /* nothing battery-backed */
    if (!gb_context_save_ram(ctx)) {
        *status = PV_ERR_SAVE_WRITE;
        gb_pv_spoke_send_error(PV_ERR_SAVE_WRITE, false, "failed to write the --save file");
        return false;
    }
    return true;
}

bool is_link_message(const Message& m) {
    return m.type == PV_MSG_LINK_ATTACH || m.type == PV_MSG_LINK_DETACH || m.type == PV_MSG_LINK_PACKET;
}

void apply_link_message(GBContext* ctx, const Message& m) {
    switch (m.type) {
    case PV_MSG_LINK_ATTACH:
        if (payload_is(m, sizeof(PvLinkAttach))) {
            PvLinkAttach a;
            memcpy(&a, m.payload.data(), sizeof(a));
            gb_serial_link_pipe_attach(ctx, a.role);
            g.link_attached = true;
        }
        break;
    case PV_MSG_LINK_DETACH:
        gb_serial_link_pipe_detach(ctx);
        g.link_attached = false;
        break;
    case PV_MSG_LINK_PACKET:
        if (payload_is(m, sizeof(PvLinkPacket))) gb_serial_link_pipe_receive(m.payload.data());
        break;
    }
}

} // namespace

extern "C" bool gb_pv_spoke_redirect_log(const char* instance_id) {
    char name[PV_IPC_NAME_MAX];
    if (!pv_log_file_name(name, sizeof(name), instance_id)) return false;
    const char* base = getenv("LOCALAPPDATA");
    if (!base || !base[0]) return false;
    std::filesystem::path dir = std::filesystem::u8path(base) / PV_DATA_DIR_NAME / PV_LOGS_DIR_NAME;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::filesystem::path file = dir / name;
    if (!_wfreopen(file.wstring().c_str(), L"w", stdout)) return false;
    if (_dup2(_fileno(stdout), _fileno(stderr)) < 0) return false;
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    fprintf(stderr, "[PV] log for instance %s\n", instance_id);
    return true;
}

extern "C" bool gb_pv_spoke_start(const char* instance_id, const char* game_id) {
    if (g.active) return true;
    if (!pv_instance_id_valid(instance_id)) {
        PV_LOG("invalid --pv-instance '%s'", instance_id ? instance_id : "");
        return false;
    }
    g.instance_id = instance_id;
    g.game_id = game_id ? game_id : "";
    g.start_ticks = GetTickCount64();

    char pipe_name[PV_IPC_NAME_MAX], shm_name[PV_IPC_NAME_MAX], event_name[PV_IPC_NAME_MAX];
    pv_pipe_name(pipe_name, sizeof(pipe_name), instance_id);
    pv_frame_shm_name(shm_name, sizeof(shm_name), instance_id);
    pv_frame_event_name(event_name, sizeof(event_name), instance_id);

    g.write_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    g.read_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    g.stop_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!g.write_event || !g.read_event || !g.stop_event) {
        PV_LOG("CreateEvent failed: %s", win_error(GetLastError()).c_str());
        return false;
    }

    /* The host created the pipe before spawning us; retry briefly while busy. */
    ULONGLONG deadline = GetTickCount64() + 5000;
    for (;;) {
        g.pipe = CreateFileA(pipe_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                             FILE_FLAG_OVERLAPPED, NULL);
        if (g.pipe != INVALID_HANDLE_VALUE) break;
        DWORD err = GetLastError();
        if (GetTickCount64() > deadline || (err != ERROR_PIPE_BUSY && err != ERROR_FILE_NOT_FOUND)) {
            PV_LOG("cannot open pipe %s: %s", pipe_name, win_error(err).c_str());
            return false;
        }
        if (err == ERROR_PIPE_BUSY) WaitNamedPipeA(pipe_name, 500);
        else Sleep(50);
    }
    DWORD mode = PIPE_READMODE_BYTE;
    SetNamedPipeHandleState(g.pipe, &mode, NULL, NULL);
    PV_LOG("connected to %s", pipe_name);

    /* Handshake first, so a version mismatch is reported before anything else. */
    PvHello hello = {};
    hello.protocol_version = PV_PROTOCOL_VERSION;
    hello.pid = GetCurrentProcessId();
    snprintf(hello.game_id, sizeof(hello.game_id), "%s", g.game_id.c_str());
    snprintf(hello.instance_id, sizeof(hello.instance_id), "%s", instance_id);
    if (!send_msg(PV_MSG_HELLO, 0, &hello, sizeof(hello))) {
        PV_LOG("failed to send HELLO");
        return false;
    }
    Message reply;
    if (!read_msg(&reply, 10000)) {
        PV_LOG("no HELLO from host");
        return false;
    }
    if (reply.type == PV_MSG_ERROR) {
        std::string text;
        if (reply.payload.size() > sizeof(PvError))
            text.assign((const char*)reply.payload.data() + sizeof(PvError), reply.payload.size() - sizeof(PvError));
        PV_LOG("host refused the connection: %s", text.c_str());
        return false;
    }
    if (reply.type != PV_MSG_HELLO || reply.payload.size() < sizeof(PvHello)) {
        gb_pv_spoke_send_error(PV_ERR_BAD_MESSAGE, true, "expected HELLO, got message 0x%04X", (unsigned)reply.type);
        return false;
    }
    PvHello host_hello;
    memcpy(&host_hello, reply.payload.data(), sizeof(host_hello));
    if (host_hello.protocol_version != PV_PROTOCOL_VERSION) {
        gb_pv_spoke_send_error(PV_ERR_VERSION, true, "protocol version mismatch: game %u, host %u",
                               (unsigned)PV_PROTOCOL_VERSION, (unsigned)host_hello.protocol_version);
        PV_LOG("protocol version mismatch: game %u, host %u", (unsigned)PV_PROTOCOL_VERSION,
               (unsigned)host_hello.protocol_version);
        return false;
    }
    host_hello.instance_id[sizeof(host_hello.instance_id) - 1] = '\0';
    if (strcmp(host_hello.instance_id, instance_id) != 0) {
        gb_pv_spoke_send_error(PV_ERR_BAD_MESSAGE, true, "host HELLO names instance '%s', expected '%s'",
                               host_hello.instance_id, instance_id);
        return false;
    }
    PV_LOG("handshake OK (protocol %u, host pid %u)", (unsigned)PV_PROTOCOL_VERSION, (unsigned)host_hello.pid);

    g.mapping = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, shm_name);
    if (g.mapping) g.frame_view = MapViewOfFile(g.mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, PV_FRAME_SHM_BYTES);
    if (!g.frame_view) {
        DWORD err = GetLastError();
        gb_pv_spoke_send_error(PV_ERR_IPC, true, "cannot map %s: %s", shm_name, win_error(err).c_str());
        PV_LOG("cannot map %s: %s", shm_name, win_error(err).c_str());
        return false;
    }
    g.frame_event = OpenEventA(EVENT_MODIFY_STATE, FALSE, event_name);
    if (!g.frame_event) {
        DWORD err = GetLastError();
        gb_pv_spoke_send_error(PV_ERR_IPC, true, "cannot open %s: %s", event_name, win_error(err).c_str());
        PV_LOG("cannot open %s: %s", event_name, win_error(err).c_str());
        return false;
    }

    g.active = true;
    g.stopping = false;
    g.pipe_closed = false;
    try {
        g.reader = std::thread(reader_main);
        g.heartbeat = std::thread(heartbeat_main);
    } catch (...) {
        gb_pv_spoke_send_error(PV_ERR_INTERNAL, true, "thread start failed");
        return false;
    }
    atexit(gb_pv_spoke_stop);
    return true;
}

extern "C" bool gb_pv_spoke_active(void) { return g.active; }

extern "C" void gb_pv_spoke_send_error(uint32_t code, bool fatal, const char* fmt, ...) {
    char text[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt ? fmt : "", ap);
    va_end(ap);
    PV_LOG("error %u%s: %s", (unsigned)code, fatal ? " (fatal)" : "", text);
    PvError err = {code};
    send_msg(PV_MSG_ERROR, fatal ? PV_FLAG_FATAL : 0, &err, sizeof(err), text, strlen(text));
}

extern "C" void gb_pv_spoke_publish_frame(const uint32_t* bgra, int width, int height, uint64_t sequence) {
    if (!g.active || !g.frame_view || !bgra || width <= 0 || height <= 0 || sequence == 0) return;
    PvFrameHeader* h = (PvFrameHeader*)g.frame_view;
    if (!g.frame_initialised || h->width != (uint32_t)width || h->height != (uint32_t)height) {
        if (!pv_frame_init(g.frame_view, (uint32_t)width, (uint32_t)height)) return;
        g.frame_initialised = true;
    }
    pv_frame_publish(g.frame_view, sequence, bgra, (uint32_t)width * 4u);
    g.last_sequence = sequence;
    if (g.frame_event) SetEvent(g.frame_event);
}

extern "C" bool gb_pv_spoke_pump(GBContext* ctx) {
    if (!g.active) return true;
    std::deque<Message> batch;
    {
        std::lock_guard<std::mutex> lock(g.queue_mutex);
        batch.swap(g.queue);
    }
    for (const Message& m : batch) {
        switch (m.type) {
        case PV_MSG_PAD:
            if (payload_is(m, sizeof(PvPad))) {
                PvPad pad;
                memcpy(&pad, m.payload.data(), sizeof(pad));
                if (pad.port == 0) gb_platform_set_pv_pad(pad.buttons); /* a Game Boy has one */
            }
            break;
        case PV_MSG_VOLUME:
            if (payload_is(m, sizeof(PvVolume))) {
                PvVolume v;
                memcpy(&v, m.payload.data(), sizeof(v));
                gb_platform_set_audio_volume(v.percent > 100 ? 100u : v.percent, v.muted != 0);
            }
            break;
        case PV_MSG_SAVE_FLUSH:
            if (payload_is(m, sizeof(PvSaveFlush))) {
                PvSaveFlush req;
                memcpy(&req, m.payload.data(), sizeof(req));
                PvSaveFlushAck ack = {req.request_id, PV_ERR_NONE};
                flush_saves(ctx, &ack.status);
                send_msg(PV_MSG_SAVE_FLUSH_ACK, 0, &ack, sizeof(ack));
                PV_LOG("SAVE_FLUSH %u -> status %u", (unsigned)req.request_id, (unsigned)ack.status);
            }
            break;
        case PV_MSG_EXIT: {
            uint32_t status;
            flush_saves(ctx, &status);
            PV_LOG("EXIT requested (flush status %u)", (unsigned)status);
            g.exit_code = PV_EXIT_OK;
            return false;
        }
        case PV_MSG_LINK_ATTACH:
        case PV_MSG_LINK_DETACH:
        case PV_MSG_LINK_PACKET:
            apply_link_message(ctx, m);
            break;
        case PV_MSG_DEBUG_RAM_READ:
            if (payload_is(m, sizeof(PvRamRead))) {
                PvRamRead rq;
                memcpy(&rq, m.payload.data(), sizeof(rq));
                PvRamData d = {rq.request_id, rq.region, rq.address, rq.length, PV_ERR_NONE};
                const uint8_t* p = debug_mem_ptr(ctx, rq.region, rq.address, rq.length);
                if (!p) {
                    d.status = PV_ERR_REFUSED;
                    d.length = 0;
                }
                send_msg(PV_MSG_DEBUG_RAM_DATA, 0, &d, sizeof(d), p, p ? rq.length : 0);
            }
            break;
        case PV_MSG_DEBUG_RAM_WRITE:
            if (payload_is(m, sizeof(PvRamWrite))) {
                PvRamWrite rq;
                memcpy(&rq, m.payload.data(), sizeof(rq));
                PvRamWriteAck ack = {rq.request_id, PV_ERR_NONE};
                uint8_t* p = debug_mem_ptr(ctx, rq.region, rq.address, rq.length);
                if (g.link_attached || !p || m.payload.size() < sizeof(rq) + rq.length) {
                    ack.status = PV_ERR_REFUSED;
                } else {
                    memcpy(p, m.payload.data() + sizeof(rq), rq.length);
                }
                send_msg(PV_MSG_DEBUG_RAM_WRITE_ACK, 0, &ack, sizeof(ack));
            }
            break;
        case PV_MSG_DEBUG_INPUT_SCRIPT: {
            std::string script(m.payload.begin(), m.payload.end());
            PV_LOG("input script received (%zu bytes)", script.size());
            gb_platform_set_input_script(script.empty() ? NULL : script.c_str());
            break;
        }
        case PV_MSG_ERROR: {
            std::string text;
            if (m.payload.size() > sizeof(PvError))
                text.assign((const char*)m.payload.data() + sizeof(PvError), m.payload.size() - sizeof(PvError));
            PV_LOG("host error: %s", text.c_str());
            if (m.flags & PV_FLAG_FATAL) {
                g.exit_code = PV_EXIT_ERROR;
                return false;
            }
            break;
        }
        default:
            gb_pv_spoke_send_error(PV_ERR_BAD_MESSAGE, false, "unknown message type 0x%04X", (unsigned)m.type);
            break;
        }
    }
    if (g.pipe_closed) {
        g.exit_code = PV_EXIT_HOST_LOST;
        return false;
    }
    return true;
}

extern "C" bool gb_pv_spoke_link_poll(GBContext* ctx, uint32_t wait_us) {
    if (!g.active) return false;
    std::vector<Message> batch;
    bool stop = false;
    auto look = [&] {
        for (auto it = g.queue.begin(); it != g.queue.end();) {
            if (is_link_message(*it)) {
                batch.push_back(std::move(*it));
                it = g.queue.erase(it);
                continue;
            }
            if (it->type == PV_MSG_EXIT || (it->type == PV_MSG_ERROR && (it->flags & PV_FLAG_FATAL))) stop = true;
            ++it;
        }
        stop = stop || g.pipe_closed;
        return stop || !batch.empty();
    };
    {
        std::unique_lock<std::mutex> lock(g.queue_mutex);
        if (wait_us == 0) look();
        else g.queue_cv.wait_for(lock, std::chrono::microseconds(wait_us), look);
    }
    for (const Message& m : batch) apply_link_message(ctx, m);
    return !stop;
}

extern "C" int gb_pv_spoke_exit_code(void) { return g.exit_code; }

extern "C" bool gb_pv_spoke_send_link_packet(const uint8_t packet[8]) {
    if (!g.active) return false;
    return send_msg(PV_MSG_LINK_PACKET, 0, packet, PV_BGB_PACKET_SIZE);
}

extern "C" void gb_pv_spoke_stop(void) {
    if (!g.active) return;
    g.active = false;
    g.stopping = true;
    if (g.stop_event) SetEvent(g.stop_event);
    g.hb_cv.notify_all();
    if (g.heartbeat.joinable()) g.heartbeat.join();
    if (g.reader.joinable()) g.reader.join();
    if (g.pipe != INVALID_HANDLE_VALUE) {
        /* No FlushFileBuffers: it blocks until the host reads. Completed writes
         * stay readable by the host after we close. */
        CloseHandle(g.pipe);
        g.pipe = INVALID_HANDLE_VALUE;
    }
    if (g.frame_view) UnmapViewOfFile(g.frame_view);
    if (g.mapping) CloseHandle(g.mapping);
    if (g.frame_event) CloseHandle(g.frame_event);
    g.frame_view = NULL;
    g.mapping = NULL;
    g.frame_event = NULL;
}

#else /* !_WIN32: spoke mode is Windows-only; keep the runtime building elsewhere. */

extern "C" bool gb_pv_spoke_redirect_log(const char*) { return false; }
extern "C" bool gb_pv_spoke_start(const char*, const char*) {
    PV_LOG("spoke mode is only implemented on Windows");
    return false;
}
extern "C" bool gb_pv_spoke_active(void) { return false; }
extern "C" void gb_pv_spoke_send_error(uint32_t, bool, const char*, ...) {}
extern "C" void gb_pv_spoke_publish_frame(const uint32_t*, int, int, uint64_t) {}
extern "C" bool gb_pv_spoke_pump(GBContext*) { return true; }
extern "C" bool gb_pv_spoke_link_poll(GBContext*, uint32_t) { return false; }
extern "C" int gb_pv_spoke_exit_code(void) { return PV_EXIT_ERROR; }
extern "C" bool gb_pv_spoke_send_link_packet(const uint8_t*) { return false; }
extern "C" void gb_pv_spoke_stop(void) {}

#endif
