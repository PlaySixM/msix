/*
 * MSix UI IPC protocol 1.0: wire format of the channel between a game process (the
 * application-side UI bridge) and a separate UI-host process.
 * Normative description: docs/runtime/UI_IPC_PROTOCOL.md. Status: see that document (agreed
 * contents are marked there; this header follows it).
 *
 * Encoding: every message is a msix_ui_ipc_header, a fixed payload struct for its type, then
 * the variable part named by the payload. Little-endian (Windows x64), natural alignment, no
 * padding beyond the explicit reserved fields; writers zero reserved fields. Both sides treat
 * every message as untrusted: the header length must equal the payload size plus the declared
 * variable part exactly, every count is checked against its MAX, unknown types are a protocol
 * error, and any violation closes the channel.
 *
 * Ownership in one line: the GAME owns view layout, z-order, visibility and keyboard focus; the
 * UI HOST owns browser views, rendering and the per-view texture rings.
 */
#ifndef MSIX_UI_IPC_H
#define MSIX_UI_IPC_H

#include <stdint.h>

#pragma pack(push, 8)

#ifdef __cplusplus
extern "C" {
#endif

/* Version = (major << 8) | minor. Majors must match; the session uses the lower minor. */
#define MSIX_UI_IPC_VERSION_1_0 0x0100u
#define MSIX_UI_IPC_VERSION MSIX_UI_IPC_VERSION_1_0

/* ---- limits ---------------------------------------------------------------------------- */
#define MSIX_UI_IPC_MAX_MESSAGE 65536u     /* header + payload + variable part */
#define MSIX_UI_IPC_MAX_VIEWS 16u          /* open views per session */
#define MSIX_UI_IPC_MIN_RING 2u
#define MSIX_UI_IPC_MAX_RING 3u
#define MSIX_UI_IPC_MAX_DIRTY 32u          /* more = whole view */
#define MSIX_UI_IPC_MAX_ID 64u             /* VIEW_OPEN resource_id, view_name, partition bytes */
#define MSIX_UI_IPC_MAX_QUERY 2048u        /* VIEW_OPEN query bytes (opaque to the UI host) */
#define MSIX_UI_IPC_MAX_TEXT 64u           /* INPUT text bytes (UTF-8) */
#define MSIX_UI_IPC_MAX_BRIDGE 65520u      /* BRIDGE json bytes: 65536 - 8 header - 8 payload */
#define MSIX_UI_IPC_MAX_ENGINE_NAME 64u
#define MSIX_UI_IPC_MAX_ERROR_TEXT 256u
#define MSIX_UI_IPC_MAX_EXTENT 16384u      /* view and surface width/height in pixels */

/* ---- message types; direction in brackets (G = game, U = UI host) ----------------------- */
#define MSIX_UI_IPC_HELLO 1u          /* G->U first message */
#define MSIX_UI_IPC_HELLO_ACK 2u      /* U->G first message */
#define MSIX_UI_IPC_VIEW_OPEN 3u      /* G->U */
#define MSIX_UI_IPC_VIEW_STATE 4u     /* U->G */
#define MSIX_UI_IPC_VIEW_SET 5u       /* G->U layout */
#define MSIX_UI_IPC_VIEW_CLOSE 6u     /* G->U */
#define MSIX_UI_IPC_RING 7u           /* U->G per view */
#define MSIX_UI_IPC_RING_ACK 8u       /* G->U */
#define MSIX_UI_IPC_FRAME_READY 9u    /* U->G */
#define MSIX_UI_IPC_INPUT 10u         /* G->U, to one view */
#define MSIX_UI_IPC_FOCUS 11u         /* G->U: which view has keyboard focus (0 = none) */
#define MSIX_UI_IPC_FOCUS_REQUEST 12u /* U->G: a page asks for focus; the game decides */
#define MSIX_UI_IPC_CURSOR 13u        /* U->G */
#define MSIX_UI_IPC_SURFACE 14u       /* G->U: surface size and scale */
#define MSIX_UI_IPC_REPAINT 15u       /* G->U */
#define MSIX_UI_IPC_BRIDGE 16u        /* both */
#define MSIX_UI_IPC_DEVICE_RESET 17u  /* G->U */
#define MSIX_UI_IPC_PING 18u          /* G->U heartbeat */
#define MSIX_UI_IPC_PONG 19u          /* U->G */
#define MSIX_UI_IPC_ERROR 20u         /* both */
#define MSIX_UI_IPC_SHUTDOWN 21u      /* G->U */

/* ERROR codes. */
#define MSIX_UI_IPC_ERR_VERSION 1u
#define MSIX_UI_IPC_ERR_ADAPTER_MISMATCH 2u
#define MSIX_UI_IPC_ERR_RING_FAILED 3u
#define MSIX_UI_IPC_ERR_MALFORMED 4u
#define MSIX_UI_IPC_ERR_ENGINE_FAILED 5u
#define MSIX_UI_IPC_ERR_TOO_LARGE 6u
#define MSIX_UI_IPC_ERR_LIMIT 7u   /* too many views, rate limit */
#define MSIX_UI_IPC_ERR_AUTH 8u    /* session nonce or process id mismatch */
#define MSIX_UI_IPC_ERR_NO_FRAMES 9u /* a loaded, visible page got no picture from the browser's GPU process */
#define MSIX_UI_IPC_ERR_NOTE 100u  /* not an error: a line for the game's log (which GPU, a GPU process restart) */

/* Capability bits: the order of msix::ui::Capabilities. Higher bits reserved. */
#define MSIX_UI_IPC_CAP_WINDOW_COMPOSITION (1u << 0)
#define MSIX_UI_IPC_CAP_OFFSCREEN_FRAMES (1u << 1)
#define MSIX_UI_IPC_CAP_SHARED_TEXTURE_FRAMES (1u << 2)
#define MSIX_UI_IPC_CAP_TRANSPARENCY (1u << 3)
#define MSIX_UI_IPC_CAP_KEYBOARD_INJECTION (1u << 4)
#define MSIX_UI_IPC_CAP_MOUSE_INJECTION (1u << 5)
#define MSIX_UI_IPC_CAP_IME_COMPOSITION (1u << 6)
#define MSIX_UI_IPC_CAP_PER_VIEW_PROCESS_ISOLATION (1u << 7)
#define MSIX_UI_IPC_CAP_STORAGE_PARTITIONS (1u << 8)

/* CURSOR shapes: msix::ui::CursorShape (msix_ui). Unknown values = POINTER. */
#define MSIX_UI_IPC_CURSOR_POINTER 0u
#define MSIX_UI_IPC_CURSOR_CROSSHAIR 1u
#define MSIX_UI_IPC_CURSOR_HAND 2u
#define MSIX_UI_IPC_CURSOR_IBEAM 3u
#define MSIX_UI_IPC_CURSOR_WAIT 4u
#define MSIX_UI_IPC_CURSOR_HELP 5u
#define MSIX_UI_IPC_CURSOR_RESIZE_EW 6u
#define MSIX_UI_IPC_CURSOR_RESIZE_NS 7u
#define MSIX_UI_IPC_CURSOR_RESIZE_NESW 8u
#define MSIX_UI_IPC_CURSOR_RESIZE_NWSE 9u
#define MSIX_UI_IPC_CURSOR_MOVE 10u
#define MSIX_UI_IPC_CURSOR_NOT_ALLOWED 11u
#define MSIX_UI_IPC_CURSOR_PROGRESS 12u
#define MSIX_UI_IPC_CURSOR_NONE 13u

/* VIEW_STATE states. */
#define MSIX_UI_IPC_VIEW_LOADING 1u
#define MSIX_UI_IPC_VIEW_READY 2u
#define MSIX_UI_IPC_VIEW_FAILED 3u   /* could not load; closed */
#define MSIX_UI_IPC_VIEW_CLOSED 4u   /* closed (by VIEW_CLOSE or by the UI host) */
#define MSIX_UI_IPC_VIEW_CRASHED 5u  /* renderer died; the UI host may reload it (then LOADING) */

/* View flags. */
#define MSIX_UI_IPC_VIEW_VISIBLE 0x1u
#define MSIX_UI_IPC_VIEW_INPUT 0x2u        /* receives input (else click-through) */
#define MSIX_UI_IPC_VIEW_TRANSPARENT 0x4u  /* transparent background */

/* ---- structures ------------------------------------------------------------------------- */

typedef struct msix_ui_ipc_header {
    uint32_t length;  /* bytes after this header */
    uint16_t type;    /* MSIX_UI_IPC_* */
    uint16_t version; /* MSIX_UI_IPC_VERSION of the sender (HELLO, HELLO_ACK: its maximum) */
} msix_ui_ipc_header;

typedef struct msix_ui_ipc_rect {
    int32_t x, y, width, height; /* surface pixels */
} msix_ui_ipc_rect;

/* HELLO: version range, session nonce (128 random bits from the game), the game's process id
 * and adapter, the surface, and limits. */
typedef struct msix_ui_ipc_hello {
    uint16_t version_min, version_max;
    uint32_t game_pid;
    uint8_t nonce[16];
    uint32_t adapter_luid_low;
    int32_t adapter_luid_high;
    uint32_t surface_width, surface_height;
    float scale;
    uint32_t max_views;
    uint32_t requested_caps;  /* MSIX_UI_IPC_CAP_* the game needs */
    uint32_t reserved0;
} msix_ui_ipc_hello;

/* HELLO_ACK: selected version, the echoed nonce, the UI host's own process id (must equal the
 * id the game started), capabilities. Followed by engine_name_size UTF-8 bytes. */
typedef struct msix_ui_ipc_hello_ack {
    uint16_t version;
    uint16_t reserved0;
    uint32_t ui_pid;
    uint8_t nonce[16];
    uint32_t capabilities;
    uint32_t max_views;
    uint32_t engine_name_size; /* <= MSIX_UI_IPC_MAX_ENGINE_NAME */
    uint32_t reserved1;
} msix_ui_ipc_hello_ack;

/* VIEW_OPEN: opens a view of an installed UI resource. Followed by resource_id, view_name,
 * partition and query bytes (UTF-8, in that order). msix_ui serves resources by id at
 * https://<id>.invalid/ and never navigates to a caller-supplied URL (B review); query is
 * opaque to the UI host and passed to the page. */
typedef struct msix_ui_ipc_view_open {
    uint32_t request; /* game-chosen, echoed in VIEW_STATE */
    uint32_t flags;   /* MSIX_UI_IPC_VIEW_* */
    msix_ui_ipc_rect bounds; /* physical pixels */
    int32_t z;
    uint16_t resource_id_size; /* 1..MSIX_UI_IPC_MAX_ID */
    uint16_t view_name_size;   /* 1..MSIX_UI_IPC_MAX_ID */
    uint16_t partition_size;   /* 0..MSIX_UI_IPC_MAX_ID */
    uint16_t reserved0;
    uint32_t query_size;       /* 0..MSIX_UI_IPC_MAX_QUERY */
} msix_ui_ipc_view_open;

typedef struct msix_ui_ipc_view_state {
    uint32_t view;    /* UI-host view id (non-zero); 0 with FAILED for a refused open */
    uint32_t request; /* VIEW_OPEN request, or 0 */
    uint32_t state;   /* MSIX_UI_IPC_VIEW_* state */
    int32_t error;    /* engine error code for FAILED/CRASHED, else 0 */
} msix_ui_ipc_view_state;

typedef struct msix_ui_ipc_view_set {
    uint32_t view;
    uint32_t flags; /* MSIX_UI_IPC_VIEW_* */
    msix_ui_ipc_rect bounds;
    int32_t z;
    uint32_t reserved0;
} msix_ui_ipc_view_set;

typedef struct msix_ui_ipc_view_ref {
    uint32_t view;
    uint32_t reserved0;
} msix_ui_ipc_view_ref; /* VIEW_CLOSE, FOCUS, FOCUS_REQUEST, REPAINT (view 0: all / none) */

/* RING: followed by slot_count uint64 handle values in the UI host's handle table. */
typedef struct msix_ui_ipc_ring {
    uint32_t view;
    uint32_t slot_count;  /* MSIX_UI_IPC_MIN_RING..MAX_RING */
    uint64_t generation;  /* per view, strictly increasing */
    uint32_t width, height; /* exactly the view bounds (physical pixels; B: no extra scale) */
    uint32_t dxgi_format; /* 87 = DXGI_FORMAT_B8G8R8A8_UNORM, premultiplied alpha */
    uint32_t reserved0;
} msix_ui_ipc_ring;

typedef struct msix_ui_ipc_ring_ack {
    uint32_t view;
    uint32_t reserved0;
    uint64_t generation;
} msix_ui_ipc_ring_ack;

/* FRAME_READY: followed by dirty_count msix_ui_ipc_rect (view pixels; 0 = whole view). */
typedef struct msix_ui_ipc_frame_ready {
    uint32_t view;
    uint32_t slot;
    uint64_t generation;
    uint64_t seq;         /* per view, strictly increasing across rings */
    uint32_t dirty_count; /* <= MSIX_UI_IPC_MAX_DIRTY */
    uint32_t reserved0;
} msix_ui_ipc_frame_ready;

/* INPUT to one view: fields of msix_rt_input_event (kinds, buttons and modifiers are the ABI's);
 * x/y in view pixels. Followed by text_size UTF-8 bytes. */
typedef struct msix_ui_ipc_input {
    uint32_t view;
    uint32_t kind;
    uint64_t time_us;
    uint32_t modifiers, button;
    int32_t x, y, wheel_delta;
    uint32_t virtual_key, scan_code, flags;
    uint32_t text_size; /* <= MSIX_UI_IPC_MAX_TEXT */
    uint32_t reserved0;
} msix_ui_ipc_input;

typedef struct msix_ui_ipc_cursor {
    uint32_t view;
    uint32_t shape; /* MSIX_UI_IPC_CURSOR_* */
} msix_ui_ipc_cursor;

typedef struct msix_ui_ipc_surface {
    uint32_t width, height; /* <= MSIX_UI_IPC_MAX_EXTENT */
    float scale;
    uint32_t reserved0;
} msix_ui_ipc_surface;

/* BRIDGE: followed by size bytes of JSON for one view's page. */
typedef struct msix_ui_ipc_bridge {
    uint32_t view;
    uint32_t size; /* <= MSIX_UI_IPC_MAX_BRIDGE */
} msix_ui_ipc_bridge;

typedef struct msix_ui_ipc_device_reset {
    uint32_t adapter_luid_low;
    int32_t adapter_luid_high;
} msix_ui_ipc_device_reset;

typedef struct msix_ui_ipc_ping {
    uint64_t seq;
} msix_ui_ipc_ping;

/* PONG is answered on the UI host's pipe I/O thread (the UI thread can stall for seconds in
 * healthy operation, B review); ui_thread_age_ms reports UI-thread liveness separately. */
typedef struct msix_ui_ipc_pong {
    uint64_t seq;
    uint32_t ui_thread_age_ms; /* time since the UI thread last ran its loop */
    uint32_t reserved0;
} msix_ui_ipc_pong;

/* ERROR: followed by text_size UTF-8 bytes (control characters stripped before logging). */
typedef struct msix_ui_ipc_error {
    uint32_t code;      /* MSIX_UI_IPC_ERR_* */
    uint32_t text_size; /* <= MSIX_UI_IPC_MAX_ERROR_TEXT */
} msix_ui_ipc_error;

/* SHUTDOWN has no payload. */

#ifdef __cplusplus
}
#endif

#pragma pack(pop)

#endif /* MSIX_UI_IPC_H */
