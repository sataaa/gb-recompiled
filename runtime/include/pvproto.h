/*
 * pvproto.h -- the Poke Vault host <-> game protocol.
 *
 * This header is the ONLY definition of:
 *   - the control messages sent over each instance's named pipe,
 *   - the shared-memory frame layout,
 *   - the pad (input) layout,
 *   - the IPC object names derived from an instance id.
 *
 * Plain C99, header-only, no dependencies beyond <stdint.h>/<stddef.h>/<stdio.h>.
 * Forks vendor a pinned copy. ANY change to this file bumps PV_PROTOCOL_VERSION.
 *
 * Wire format (all integers little-endian, structs below have no implicit
 * padding and are checked with static asserts):
 *
 *     u32 length   -- number of payload bytes that follow the 8-byte header
 *     u16 type     -- PvMsgType
 *     u16 flags    -- PV_FLAG_*
 *     u8  payload[length]
 *
 * Connection: the host creates the pipe, the frame mapping and the frame event
 * BEFORE it spawns the game. The game connects, then sends PV_MSG_HELLO.
 * The host answers with its own PV_MSG_HELLO. Either side that sees a
 * protocol_version different from its own sends PV_MSG_ERROR (PV_ERR_VERSION,
 * PV_FLAG_FATAL) and closes the connection; the game then exits.
 */
#ifndef POKEVAULT_PVPROTO_H
#define POKEVAULT_PVPROTO_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------- */
/* Version                                                                   */
/* ------------------------------------------------------------------------- */

#define PV_PROTOCOL_VERSION 2u

/* ------------------------------------------------------------------------- */
/* Static assert helper (C11 / C++11, no-op on older compilers)              */
/* ------------------------------------------------------------------------- */

#if defined(__cplusplus) && __cplusplus >= 201103L
#define PV_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define PV_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#else
/* C99 fallback: a negative array size fails to compile. */
#define PV_CONCAT_(a, b) a##b
#define PV_CONCAT(a, b) PV_CONCAT_(a, b)
#define PV_STATIC_ASSERT(cond, msg) typedef char PV_CONCAT(pv_static_assert_, __LINE__)[(cond) ? 1 : -1]
#endif

/* ------------------------------------------------------------------------- */
/* Instance ids and IPC names                                                */
/* ------------------------------------------------------------------------- */

/* Instance ids are "<gameId>-<n>" (host-assigned), ASCII [A-Za-z0-9_-]. */
#define PV_INSTANCE_ID_MAX 63u /* characters, excluding the terminator */
#define PV_GAME_ID_MAX 31u

/* printf formats; the single %s is the instance id. */
#define PV_PIPE_NAME_FMT        "\\\\.\\pipe\\PokeVault.%s"
#define PV_FRAME_SHM_NAME_FMT   "Local\\PokeVault.%s.frame"
#define PV_FRAME_EVENT_NAME_FMT "Local\\PokeVault.%s.frameready"
/* Log file name, relative to %LOCALAPPDATA%\PokeVault\logs\ */
#define PV_LOG_FILE_FMT         "%s.log"

#define PV_DATA_DIR_NAME     "PokeVault" /* under %LOCALAPPDATA% */
#define PV_LOGS_DIR_NAME     "logs"
#define PV_SESSIONS_DIR_NAME "sessions"
#define PV_SAVES_DIR_NAME    "saves"
#define PV_GAMEDATA_DIR_NAME "gamedata"

#define PV_IPC_NAME_MAX 128u /* buffer size that fits every name above */

static inline int pv_instance_id_valid(const char* id) {
    size_t n = 0;
    if (!id || !id[0]) return 0;
    for (; id[n]; n++) {
        char c = id[n];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok || n >= PV_INSTANCE_ID_MAX) return 0;
    }
    return 1;
}

/* Each returns 1 on success, 0 if the id is invalid or the buffer too small. */
static inline int pv_format_name(char* out, size_t cap, const char* fmt, const char* instance_id) {
    int n;
    if (!out || cap == 0 || !pv_instance_id_valid(instance_id)) return 0;
    n = snprintf(out, cap, fmt, instance_id);
    return n > 0 && (size_t)n < cap;
}
static inline int pv_pipe_name(char* out, size_t cap, const char* id) {
    return pv_format_name(out, cap, PV_PIPE_NAME_FMT, id);
}
static inline int pv_frame_shm_name(char* out, size_t cap, const char* id) {
    return pv_format_name(out, cap, PV_FRAME_SHM_NAME_FMT, id);
}
static inline int pv_frame_event_name(char* out, size_t cap, const char* id) {
    return pv_format_name(out, cap, PV_FRAME_EVENT_NAME_FMT, id);
}
static inline int pv_log_file_name(char* out, size_t cap, const char* id) {
    return pv_format_name(out, cap, PV_LOG_FILE_FMT, id);
}

/* ------------------------------------------------------------------------- */
/* Message header                                                            */
/* ------------------------------------------------------------------------- */

#define PV_MSG_HEADER_SIZE 8u
#define PV_MSG_MAX_PAYLOAD 65536u /* larger lengths are a protocol error */

typedef struct PvMsgHeader {
    uint32_t length; /* payload bytes after this header */
    uint16_t type;   /* PvMsgType */
    uint16_t flags;  /* PV_FLAG_* */
} PvMsgHeader;
PV_STATIC_ASSERT(sizeof(PvMsgHeader) == PV_MSG_HEADER_SIZE, "PvMsgHeader size");

/* flags */
#define PV_FLAG_FATAL 0x0001u /* PV_MSG_ERROR only: the sender exits after this message */

typedef enum PvMsgType {
    /* lifecycle */
    PV_MSG_HELLO          = 0x0001, /* both ways, PvHello                       */
    PV_MSG_ERROR          = 0x0002, /* game -> host (host -> game on handshake), PvError + utf8 text */
    PV_MSG_HEARTBEAT      = 0x0003, /* game -> host, every 1 s from its own thread, PvHeartbeat */
    PV_MSG_EXIT           = 0x0004, /* host -> game, no payload: flush saves, exit with code 0 */

    /* input and audio */
    PV_MSG_PAD            = 0x0010, /* host -> game, PvPad (full state, not deltas) */
    PV_MSG_VOLUME         = 0x0011, /* host -> game, PvVolume                    */
    PV_MSG_RUMBLE         = 0x0012, /* game -> host, PvRumble, sent on every change */

    /* saves */
    PV_MSG_SAVE_FLUSH     = 0x0020, /* host -> game, PvSaveFlush                 */
    PV_MSG_SAVE_FLUSH_ACK = 0x0021, /* game -> host, PvSaveFlushAck              */

    /* link cable: one message carries exactly one unedited BGB 1.4 packet */
    PV_MSG_LINK_ATTACH    = 0x0030, /* host -> game, PvLinkAttach                */
    PV_MSG_LINK_DETACH    = 0x0031, /* host -> game, no payload                  */
    PV_MSG_LINK_PACKET    = 0x0032, /* both ways, PvLinkPacket                    */

    /* debug: Game Boy games only, the others log these and ignore them */
    PV_MSG_DEBUG_RAM_READ      = 0x0040, /* host -> game, PvRamRead                   */
    PV_MSG_DEBUG_RAM_DATA      = 0x0041, /* game -> host, PvRamData + bytes           */
    PV_MSG_DEBUG_RAM_WRITE     = 0x0042, /* host -> game, PvRamWrite + bytes          */
    PV_MSG_DEBUG_RAM_WRITE_ACK = 0x0043, /* game -> host, PvRamWriteAck               */
    PV_MSG_DEBUG_INPUT_SCRIPT  = 0x0044  /* host -> game, utf8 frame-anchored input script
                                            ("frame:buttons:duration,..." -- same syntax as
                                            the GB fork's --input); replaces any previous script */
} PvMsgType;

/* ------------------------------------------------------------------------- */
/* Payloads                                                                  */
/* ------------------------------------------------------------------------- */

typedef struct PvHello {
    uint32_t protocol_version;               /* PV_PROTOCOL_VERSION of the sender */
    uint32_t pid;                            /* sender process id */
    char game_id[PV_GAME_ID_MAX + 1];        /* game -> host: catalogue id; host -> game: empty */
    char instance_id[PV_INSTANCE_ID_MAX + 1];/* the --pv-instance value (echoed by the host) */
} PvHello;
PV_STATIC_ASSERT(sizeof(PvHello) == 104, "PvHello size");

typedef enum PvErrorCode {
    PV_ERR_NONE        = 0,
    PV_ERR_VERSION     = 1, /* protocol version mismatch */
    PV_ERR_BAD_MESSAGE = 2, /* malformed or unknown message */
    PV_ERR_ROM         = 3, /* ROM missing, wrong size or wrong hash */
    PV_ERR_SAVE_READ   = 4,
    PV_ERR_SAVE_WRITE  = 5,
    PV_ERR_IPC         = 6, /* pipe / shared memory / event failure */
    PV_ERR_REFUSED     = 7, /* request refused in the current state (e.g. debug write while linked) */
    PV_ERR_ARGS        = 8, /* bad command line */
    PV_ERR_INTERNAL    = 9
} PvErrorCode;

/* Game process exit codes (the host reads them after the process ends). */
#define PV_EXIT_OK        0 /* EXIT handled: save flushed, clean shutdown */
#define PV_EXIT_ERROR     1 /* fatal error; a PV_MSG_ERROR was sent first when the pipe was up */
#define PV_EXIT_ARGS      2 /* bad or missing command line (--pv-instance, --save, --rom) */
#define PV_EXIT_HOST_LOST 3 /* pipe closed without EXIT: the host went away */

/* Followed by (length - sizeof(PvError)) bytes of UTF-8 text, not terminated. */
typedef struct PvError {
    uint32_t code; /* PvErrorCode */
} PvError;
PV_STATIC_ASSERT(sizeof(PvError) == 4, "PvError size");

typedef struct PvHeartbeat {
    uint64_t frame_sequence; /* last published frame sequence (0 before the first frame) */
    uint32_t uptime_ms;
    uint32_t reserved;
} PvHeartbeat;
PV_STATIC_ASSERT(sizeof(PvHeartbeat) == 16, "PvHeartbeat size");

/* Pad state: u32 button mask + two int8 analog axes. Bit set = pressed. */
#define PV_PAD_A        (1u << 0)
#define PV_PAD_B        (1u << 1)
#define PV_PAD_SELECT   (1u << 2)
#define PV_PAD_START    (1u << 3)
#define PV_PAD_RIGHT    (1u << 4)
#define PV_PAD_LEFT     (1u << 5)
#define PV_PAD_UP       (1u << 6)
#define PV_PAD_DOWN     (1u << 7)
#define PV_PAD_L        (1u << 8)  /* N64 */
#define PV_PAD_R        (1u << 9)  /* N64 */
#define PV_PAD_Z        (1u << 10) /* N64 */
#define PV_PAD_C_UP     (1u << 11) /* N64 */
#define PV_PAD_C_DOWN   (1u << 12) /* N64 */
#define PV_PAD_C_LEFT   (1u << 13) /* N64 */
#define PV_PAD_C_RIGHT  (1u << 14) /* N64 */
#define PV_PAD_GB_MASK  0x000000FFu

#define PV_PAD_PORTS 4u /* controller ports of an N64; Game Boy games only use port 0 */
#define PV_PAD_UNPLUGGED 0x01u /* PvPad.flags: no controller in this port, the rest is ignored */

/* The state of one controller port. Until its first PV_MSG_PAD a port is empty,
 * except port 0, which starts with an idle controller. */
typedef struct PvPad {
    uint32_t buttons; /* PV_PAD_* */
    int8_t axis_x;    /* -128..127, right positive; an N64 stick reaches about 80 */
    int8_t axis_y;    /* -128..127, up positive */
    uint8_t port;     /* 0..PV_PAD_PORTS-1 */
    uint8_t flags;    /* PV_PAD_UNPLUGGED */
} PvPad;
PV_STATIC_ASSERT(sizeof(PvPad) == 8, "PvPad size");

/* The motor of the controller in one port. */
typedef struct PvRumble {
    uint8_t port; /* 0..PV_PAD_PORTS-1 */
    uint8_t on;   /* 0 or 1 */
    uint16_t reserved;
} PvRumble;
PV_STATIC_ASSERT(sizeof(PvRumble) == 4, "PvRumble size");

typedef struct PvVolume {
    uint8_t percent; /* 0..100 */
    uint8_t muted;   /* 0 or 1 */
    uint16_t reserved;
} PvVolume;
PV_STATIC_ASSERT(sizeof(PvVolume) == 4, "PvVolume size");

/* The game writes battery RAM (and RTC, if any) to its --save path, then acks. */
typedef struct PvSaveFlush {
    uint32_t request_id;
} PvSaveFlush;
PV_STATIC_ASSERT(sizeof(PvSaveFlush) == 4, "PvSaveFlush size");

typedef struct PvSaveFlushAck {
    uint32_t request_id;
    uint32_t status; /* PV_ERR_NONE on success, else PvErrorCode (a PV_MSG_ERROR precedes it) */
} PvSaveFlushAck;
PV_STATIC_ASSERT(sizeof(PvSaveFlushAck) == 8, "PvSaveFlushAck size");

/* Link roles are assigned by the host at runtime; plugged/unplugged state is host state. */
#define PV_LINK_ROLE_A 0u
#define PV_LINK_ROLE_B 1u

typedef struct PvLinkAttach {
    uint8_t role; /* PV_LINK_ROLE_* */
    uint8_t reserved[3];
} PvLinkAttach;
PV_STATIC_ASSERT(sizeof(PvLinkAttach) == 4, "PvLinkAttach size");

#define PV_BGB_PACKET_SIZE 8u
typedef struct PvLinkPacket {
    uint8_t bgb[PV_BGB_PACKET_SIZE]; /* one BGB 1.4 packet, exactly as produced by the sender */
} PvLinkPacket;
PV_STATIC_ASSERT(sizeof(PvLinkPacket) == 8, "PvLinkPacket size");

/* Debug memory regions */
#define PV_MEM_BUS      0u /* CPU address space; only WRAM 0xC000-0xDFFF and HRAM 0xFF80-0xFFFE */
#define PV_MEM_CART_RAM 1u /* offset into battery-backed cartridge RAM (same bytes as the .sav) */
#define PV_DEBUG_RAM_MAX 4096u

typedef struct PvRamRead {
    uint32_t request_id;
    uint32_t region;  /* PV_MEM_* */
    uint32_t address;
    uint32_t length;  /* <= PV_DEBUG_RAM_MAX */
} PvRamRead;
PV_STATIC_ASSERT(sizeof(PvRamRead) == 16, "PvRamRead size");

/* Followed by `length` bytes (0 when status != PV_ERR_NONE). */
typedef struct PvRamData {
    uint32_t request_id;
    uint32_t region;
    uint32_t address;
    uint32_t length;
    uint32_t status; /* PvErrorCode */
} PvRamData;
PV_STATIC_ASSERT(sizeof(PvRamData) == 20, "PvRamData size");

/* Followed by `length` bytes. Refused (PV_ERR_REFUSED) while a link is attached. */
typedef struct PvRamWrite {
    uint32_t request_id;
    uint32_t region;
    uint32_t address;
    uint32_t length;
} PvRamWrite;
PV_STATIC_ASSERT(sizeof(PvRamWrite) == 16, "PvRamWrite size");

typedef struct PvRamWriteAck {
    uint32_t request_id;
    uint32_t status; /* PvErrorCode */
} PvRamWriteAck;
PV_STATIC_ASSERT(sizeof(PvRamWriteAck) == 8, "PvRamWriteAck size");

/* ------------------------------------------------------------------------- */
/* Shared-memory frame buffer                                                */
/* ------------------------------------------------------------------------- */
/*
 * The host creates a page-file-backed mapping of PV_FRAME_SHM_BYTES named
 * pv_frame_shm_name(), zero-filled, plus an auto-reset event named
 * pv_frame_event_name(). The game fills the header fields once (magic last),
 * then for every completed frame:
 *
 *     seq  = previous seq + 1          (first frame is 1)
 *     slot = seq % PV_FRAME_SLOT_COUNT
 *     slot_sequence[slot] = 0          ; barrier
 *     write pixels to slot             ; barrier
 *     slot_sequence[slot] = seq        ; barrier
 *     sequence = seq                   ; SetEvent(frameready)
 *
 * Pixels are BGRA8 (B at the lowest address), top-left origin, `stride` bytes
 * per row. The reader takes seq = sequence, copies slot seq % 2 and accepts
 * the copy only if slot_sequence[slot] == seq both before and after the copy
 * (pv_frame_read below).
 *
 * `sequence` counts published pictures. Game Boy games publish one per frame,
 * about 60 a second. Others publish only when the picture changed, so a still
 * screen publishes nothing and the sequence does not measure time.
 */
#define PV_FRAME_MAGIC      0x42465650u /* 'P','V','F','B' in memory */
#define PV_FRAME_SLOT_COUNT 2u
#define PV_FRAME_MAX_WIDTH  1280u
#define PV_FRAME_MAX_HEIGHT 960u
#define PV_FRAME_HEADER_BYTES 4096u
#define PV_FRAME_SLOT_BYTES (PV_FRAME_MAX_WIDTH * PV_FRAME_MAX_HEIGHT * 4u)
#define PV_FRAME_SHM_BYTES  (PV_FRAME_HEADER_BYTES + PV_FRAME_SLOT_COUNT * PV_FRAME_SLOT_BYTES)

typedef struct PvFrameHeader {
    uint32_t magic;       /* PV_FRAME_MAGIC once the game has initialised the header */
    uint32_t version;     /* PV_PROTOCOL_VERSION */
    uint32_t width;       /* pixels */
    uint32_t height;      /* pixels */
    uint32_t stride;      /* bytes per row */
    uint32_t slot_count;  /* PV_FRAME_SLOT_COUNT */
    uint32_t slot_offset; /* byte offset of slot 0 from the start of the mapping (PV_FRAME_HEADER_BYTES) */
    uint32_t slot_bytes;  /* bytes between slots (PV_FRAME_SLOT_BYTES) */
    volatile uint64_t sequence;                          /* latest complete frame, 0 = none */
    volatile uint64_t slot_sequence[PV_FRAME_SLOT_COUNT];/* 0 while a slot is being written */
    uint64_t reserved;
} PvFrameHeader;
PV_STATIC_ASSERT(sizeof(PvFrameHeader) == 64, "PvFrameHeader size");

#if defined(_MSC_VER)
#include <intrin.h>
#if defined(_M_X64) || defined(_M_IX86)
#define PV_MEMORY_BARRIER() _mm_mfence()
#else
#define PV_MEMORY_BARRIER() __dmb(_ARM64_BARRIER_ISH)
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define PV_MEMORY_BARRIER() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#else
#define PV_MEMORY_BARRIER() ((void)0)
#endif

static inline uint8_t* pv_frame_slot_pixels(void* mapping, uint32_t slot) {
    return (uint8_t*)mapping + PV_FRAME_HEADER_BYTES + (size_t)slot * PV_FRAME_SLOT_BYTES;
}

/* Game side: initialise the header. Returns 0 if the size does not fit. */
static inline int pv_frame_init(void* mapping, uint32_t width, uint32_t height) {
    PvFrameHeader* h = (PvFrameHeader*)mapping;
    if (!mapping || width == 0 || height == 0 ||
        width > PV_FRAME_MAX_WIDTH || height > PV_FRAME_MAX_HEIGHT) return 0;
    h->magic = 0;
    PV_MEMORY_BARRIER();
    h->version = PV_PROTOCOL_VERSION;
    h->width = width;
    h->height = height;
    h->stride = width * 4u;
    h->slot_count = PV_FRAME_SLOT_COUNT;
    h->slot_offset = PV_FRAME_HEADER_BYTES;
    h->slot_bytes = PV_FRAME_SLOT_BYTES;
    h->sequence = 0;
    h->slot_sequence[0] = 0;
    h->slot_sequence[1] = 0;
    PV_MEMORY_BARRIER();
    h->magic = PV_FRAME_MAGIC;
    PV_MEMORY_BARRIER();
    return 1;
}

/* Game side: publish one frame of BGRA8 rows (src_stride bytes apart). */
static inline void pv_frame_publish(void* mapping, uint64_t seq, const void* src, uint32_t src_stride) {
    PvFrameHeader* h = (PvFrameHeader*)mapping;
    uint32_t slot = (uint32_t)(seq % PV_FRAME_SLOT_COUNT);
    uint8_t* dst = pv_frame_slot_pixels(mapping, slot);
    uint32_t y;
    h->slot_sequence[slot] = 0;
    PV_MEMORY_BARRIER();
    for (y = 0; y < h->height; y++) {
        memcpy(dst + (size_t)y * h->stride, (const uint8_t*)src + (size_t)y * src_stride, h->stride);
    }
    PV_MEMORY_BARRIER();
    h->slot_sequence[slot] = seq;
    PV_MEMORY_BARRIER();
    h->sequence = seq;
    PV_MEMORY_BARRIER();
}

/* Host side: copy the latest complete frame into dst (at least stride*height
 * bytes). Returns its sequence, or 0 if no frame is available or the copy tore
 * (try again). */
static inline uint64_t pv_frame_read(const void* mapping, void* dst, size_t dst_cap) {
    const PvFrameHeader* h = (const PvFrameHeader*)mapping;
    uint64_t seq;
    uint32_t slot;
    size_t bytes;
    if (!mapping || h->magic != PV_FRAME_MAGIC || h->version != PV_PROTOCOL_VERSION) return 0;
    PV_MEMORY_BARRIER();
    seq = h->sequence;
    if (seq == 0) return 0;
    slot = (uint32_t)(seq % PV_FRAME_SLOT_COUNT);
    bytes = (size_t)h->stride * h->height;
    if (bytes > dst_cap || bytes > PV_FRAME_SLOT_BYTES) return 0;
    PV_MEMORY_BARRIER();
    if (h->slot_sequence[slot] != seq) return 0;
    PV_MEMORY_BARRIER();
    memcpy(dst, pv_frame_slot_pixels((void*)mapping, slot), bytes);
    PV_MEMORY_BARRIER();
    if (h->slot_sequence[slot] != seq) return 0;
    return seq;
}

/* ------------------------------------------------------------------------- */
/* Little-endian helpers for (de)serialising headers on any host             */
/* ------------------------------------------------------------------------- */

static inline void pv_put_u16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void pv_put_u32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline uint16_t pv_get_u16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t pv_get_u32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void pv_encode_header(uint8_t out[PV_MSG_HEADER_SIZE], uint32_t length, uint16_t type, uint16_t flags) {
    pv_put_u32(out, length);
    pv_put_u16(out + 4, type);
    pv_put_u16(out + 6, flags);
}

static inline PvMsgHeader pv_decode_header(const uint8_t in[PV_MSG_HEADER_SIZE]) {
    PvMsgHeader h;
    h.length = pv_get_u32(in);
    h.type = pv_get_u16(in + 4);
    h.flags = pv_get_u16(in + 6);
    return h;
}

#ifdef __cplusplus
}
#endif

#endif /* POKEVAULT_PVPROTO_H */
