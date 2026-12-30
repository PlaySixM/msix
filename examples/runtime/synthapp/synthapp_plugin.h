/*
 * SynthApp plugin interface, version 3.
 *
 * SynthApp is a small synthetic "open world" application owned by this project. It exists to
 * validate the MSix runtime ABI without any proprietary binary. This header is SynthApp's own
 * documented extension interface: it deliberately does NOT follow MSix conventions, so that a
 * provider has real translation to do.
 *
 *   Units       centimetres
 *   Axes        left-handed, +Y up, +Z forward, +X right
 *   Yaw         degrees about +Y, clockwise seen from above, 0 = facing +Z
 *   Objects     sa_object is an index + 1; indices ARE REUSED after an object is destroyed,
 *               and every world load destroys all objects (no generations)
 *   Threads     every call and callback happens on the SynthApp main thread (this version
 *               renders on the main thread too; render_thread_id reports it)
 *   Init        sa_plugin_init must fill `out` before calling back into the host: in test
 *               mode a plugin may drive ticks (test_step) from inside its init
 *
 * Loading: SynthApp loads only plugins named on its command line (--plugin <absolute path>),
 * with LoadLibraryExW and LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32. It
 * calls the exported sa_plugin_init once, after the first world has loaded, and
 * sa_plugin_api.on_shutdown before unloading the plugin.
 */
#ifndef SYNTHAPP_PLUGIN_H
#define SYNTHAPP_PLUGIN_H

#include <stdint.h>

#ifdef __cplusplus
#define SA_EXTERN_C extern "C"
#else
#define SA_EXTERN_C
#endif
#define SA_PLUGIN_EXPORT SA_EXTERN_C __declspec(dllexport)

#define SA_PLUGIN_API_VERSION 3u
#define SA_PLUGIN_INIT_SYMBOL "sa_plugin_init"

typedef uint32_t sa_object; /* 0 = none */

typedef struct sa_vec3 {
    float x, y, z; /* centimetres */
} sa_vec3;

typedef struct sa_transform {
    sa_vec3 position;
    float yaw_deg;
} sa_transform;

/* ---- models and looks (SynthApp's appearance system) ---------------------------------- */

#define SA_MODEL_CHARACTER 0x1u /* has a look */
#define SA_MODEL_PROP 0x2u

#define SA_LOOK_NUMBER 1 /* number within [min, max] */
#define SA_LOOK_MORPH 2  /* face morph weight within [min, max] */
#define SA_LOOK_COLOR 3  /* rgb, each 0..255 */
#define SA_LOOK_CHOICE 4 /* one of `choices` (may allow "none") */

#define SA_LOOK_SPAWN_ONLY 0x1u /* cannot change after spawn */
#define SA_LOOK_ALLOW_NONE 0x2u /* CHOICE may be empty */

typedef struct sa_look_param {
    const char* key;       /* e.g. "face.jaw", "outfit.top", "acc.hat" */
    const char* category;  /* "body", "face", "hair", "colour", "outfit", "accessory" */
    int type;              /* SA_LOOK_* */
    double min, max, def;  /* NUMBER, MORPH */
    uint32_t flags;        /* SA_LOOK_SPAWN_ONLY | SA_LOOK_ALLOW_NONE */
    uint32_t choice_count;
    const char* const* choices; /* CHOICE: asset names */
} sa_look_param;

typedef struct sa_look_value {
    int type;          /* SA_LOOK_* */
    double number;     /* NUMBER, MORPH */
    uint8_t rgb[3];    /* COLOR */
    const char* choice; /* CHOICE: asset name, or NULL for none */
} sa_look_value;

/* ---- interiors ------------------------------------------------------------------------ */

#define SA_INTERIOR_STREAMED 0x1u   /* load_interior before entering */
#define SA_INTERIOR_INSTANCED 0x2u  /* isolated copies per instance key */
#define SA_INTERIOR_RELOADS 0x4u    /* entering reloads the world (objects destroyed) */
#define SA_INTERIOR_MISSING 0x8u    /* listed in the catalogue but absent from this build */
#define SA_INTERIOR_PROPERTY 0x10u  /* catalogued as a property */

typedef struct sa_interior_info {
    const char* name;    /* e.g. "apartment_03" */
    uint32_t flags;      /* SA_INTERIOR_* */
    uint32_t capacity;
    sa_transform door;   /* exterior entrance */
} sa_interior_info;

/* ---- input and rendering --------------------------------------------------------------- */

#define SA_INPUT_KEY_DOWN 1
#define SA_INPUT_KEY_UP 2
#define SA_INPUT_CHAR 3       /* utf8 holds one committed character sequence */
#define SA_INPUT_MOUSE_MOVE 4
#define SA_INPUT_MOUSE_DOWN 5 /* button: 1 left, 2 right, 3 middle */
#define SA_INPUT_MOUSE_UP 6
#define SA_INPUT_WHEEL 7

typedef struct sa_input {
    int type;
    uint32_t vk;      /* Windows virtual key */
    int x, y;         /* client pixels */
    int button;
    int wheel;        /* 120 per notch */
    char utf8[8];
    double time_s;
} sa_input;

typedef struct sa_render_info {
    void* device;        /* ID3D11Device* */
    void* context;       /* ID3D11DeviceContext* (immediate) */
    void* render_target; /* ID3D11RenderTargetView* */
    uint32_t width, height, dxgi_format;
    uint64_t frame;
} sa_render_info;

#define SA_DEVICE_CREATED 1
#define SA_DEVICE_LOST 2

/* ---- host API -------------------------------------------------------------------------- */

#define SA_SPAWN_SCRIPTED 0x1u /* no AI, no physics, never saved: driven only by the plugin */

typedef struct sa_host_api {
    uint32_t version; /* SA_PLUGIN_API_VERSION */
    void* host;

    double (*time_seconds)(void* host);
    void (*log)(void* host, const char* message);
    uint32_t (*main_thread_id)(void* host);
    uint32_t (*render_thread_id)(void* host);

    /* World: serial increments with each load; 0 while no world is loaded. */
    uint32_t (*world_serial)(void* host);

    /* Objects. */
    sa_object (*spawn)(void* host, const char* model, const sa_transform* t, uint32_t flags);
    int (*set_transform)(void* host, sa_object o, const sa_transform* t);
    void (*destroy)(void* host, sa_object o);
    int (*exists)(void* host, sa_object o);

    /* Models and looks. */
    uint32_t (*model_count)(void* host);
    const char* (*model_name)(void* host, uint32_t index);
    uint32_t (*model_flags)(void* host, const char* model);
    uint32_t (*look_param_count)(void* host, const char* model);
    const sa_look_param* (*look_param)(void* host, const char* model, uint32_t index);
    /* Returns 0 on success, -1 unknown key, -2 bad value, -3 spawn-only after spawn. */
    int (*set_look)(void* host, sa_object o, const char* key, const sa_look_value* value);
    int (*get_look)(void* host, sa_object o, const char* key, sa_look_value* out);

    /* The player. */
    int (*player_transform)(void* host, sa_transform* out);
    void (*player_input)(void* host, float* move_right, float* move_forward, int* focused);
    const char* (*player_model)(void* host);

    /* Interiors. */
    uint32_t (*interior_count)(void* host);
    const sa_interior_info* (*interior)(void* host, uint32_t index);
    /* 0 started, -1 unknown, -2 missing from this build. Completion: interior_state. */
    int (*load_interior)(void* host, const char* name);
    void (*unload_interior)(void* host, const char* name);
    /* 0 unknown, 1 known, 2 loading, 3 loaded, -1 missing. */
    int (*interior_state)(void* host, const char* name);
    /* Moves the player into `name` (NULL = outside) at `at`. 0 ok, -1 unknown, -2 not loaded. */
    int (*move_player)(void* host, const char* name, uint32_t instance, const sa_transform* at);
    const char* (*player_interior)(void* host, uint32_t* instance);

    /* Test mode only (--test-mode): drive SynthApp from a plugin. -1 when not in test mode. */
    int (*test_step)(void* host, uint32_t ticks);
    int (*test_reload_world)(void* host);
    int (*test_unload_world)(void* host);
    int (*test_load_world)(void* host);
    int (*test_render)(void* host, uint32_t frames);
    int (*test_device_loss)(void* host);
} sa_host_api;

typedef struct sa_plugin_api {
    void* self;
    void (*on_tick)(void* self, double dt_seconds);           /* after the world step */
    void (*on_world_loaded)(void* self, uint32_t serial);
    void (*on_world_unloading)(void* self, uint32_t serial);  /* objects still exist */
    void (*on_object_destroyed)(void* self, sa_object o);     /* destroyed by SynthApp itself */
    void (*on_device)(void* self, int event, void* device);   /* render thread */
    void (*on_render)(void* self, const sa_render_info* r);   /* render thread, after the scene */
    int (*on_input)(void* self, const sa_input* in);          /* main thread; non-zero = consumed */
    int (*input_blocked)(void* self, int keyboard);           /* non-zero: hide this class from gameplay */
    void (*on_shutdown)(void* self);
} sa_plugin_api;

/* Exported by a plugin. `args` is the plugin's --plugin-args string (may be empty).
 * Returns 0 on success; the plugin fills `out`. */
typedef int (*sa_plugin_init_fn)(const sa_host_api* host, const char* args, sa_plugin_api* out);

#endif /* SYNTHAPP_PLUGIN_H */
