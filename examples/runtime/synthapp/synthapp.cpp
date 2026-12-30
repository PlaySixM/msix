// SynthApp: a small synthetic open-world application, independent of any proprietary binary.
// It exposes its own plugin interface (synthapp_plugin.h) so the MSix runtime ABI can be
// validated end to end. Deterministic: a fixed 60 Hz step, a seeded RNG, scripted input in
// headless mode.
//
//   synthapp [--headless] [--mouse-script] [--size WxH] [--ticks N] [--seed S] [--test-mode] [--trace file]
//            [--reload-every N] [--plugin <absolute.dll> [--plugin-args "..."]]...
//
// --headless renders to an off-screen target on WARP and feeds scripted input; without it a
// window opens (WASD moves the player, F1 is forwarded to plugins).
#include "synthapp_plugin.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <crtdbg.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")

using Microsoft::WRL::ComPtr;

namespace {

constexpr double k_dt = 1.0 / 60.0;
constexpr float k_cull_distance_cm = 25000.f; // scripted objects beyond 250 m are destroyed

// ---- static catalogue: models, looks, interiors ------------------------------------------------

const char* const k_hair[] = {"hair_bald", "hair_short", "hair_long", "hair_braids"};
const char* const k_tops[] = {"top_tshirt_01", "top_jacket_02", "top_hoodie_03"};
const char* const k_legs[] = {"legs_jeans_01", "legs_shorts_02"};
const char* const k_feet[] = {"feet_sneakers_01", "feet_boots_02"};
const char* const k_hats[] = {"hat_cap_01", "hat_beanie_02"};
const char* const k_glasses[] = {"glasses_round_01"};
const char* const k_antenna[] = {"antenna_short", "antenna_dish"};

const sa_look_param k_human_look[] = {
    {"body.height", "body", SA_LOOK_NUMBER, 0.8, 1.2, 1.0, SA_LOOK_SPAWN_ONLY, 0, nullptr},
    {"body.build", "body", SA_LOOK_NUMBER, 0.0, 1.0, 0.5, 0, 0, nullptr},
    {"face.jaw", "face", SA_LOOK_MORPH, -1.0, 1.0, 0.0, 0, 0, nullptr},
    {"face.nose", "face", SA_LOOK_MORPH, -1.0, 1.0, 0.0, 0, 0, nullptr},
    {"face.eyes", "face", SA_LOOK_MORPH, -1.0, 1.0, 0.0, 0, 0, nullptr},
    {"hair.style", "hair", SA_LOOK_CHOICE, 0, 0, 0, 0, 4, k_hair},
    {"colour.skin", "colour", SA_LOOK_COLOR, 0, 0, 0, 0, 0, nullptr},
    {"colour.hair", "colour", SA_LOOK_COLOR, 0, 0, 0, 0, 0, nullptr},
    {"outfit.top", "outfit", SA_LOOK_CHOICE, 0, 0, 0, 0, 3, k_tops},
    {"outfit.legs", "outfit", SA_LOOK_CHOICE, 0, 0, 0, 0, 2, k_legs},
    {"outfit.feet", "outfit", SA_LOOK_CHOICE, 0, 0, 0, 0, 2, k_feet},
    {"acc.hat", "accessory", SA_LOOK_CHOICE, 0, 0, 0, SA_LOOK_ALLOW_NONE, 2, k_hats},
    {"acc.glasses", "accessory", SA_LOOK_CHOICE, 0, 0, 0, SA_LOOK_ALLOW_NONE, 1, k_glasses},
};
// synth.citizen (C004): a character model covering every role of the server's appearance
// schema, so a character creator can drive it through msix.character. Every value is invented.
const char* const k_parents[] = {"parent_01", "parent_02", "parent_03", "parent_04", "parent_05", "parent_06",
                                 "parent_07", "parent_08", "parent_09", "parent_10", "parent_11", "parent_12"};
const char* const k_skin_tones[] = {"skin_01", "skin_02", "skin_03", "skin_04", "skin_05",
                                    "skin_06", "skin_07", "skin_08", "skin_09", "skin_10"};
const char* const k_eye_colours[] = {"eyes_01", "eyes_02", "eyes_03", "eyes_04", "eyes_05", "eyes_06", "eyes_07", "eyes_08"};
const char* const k_hair_styles[] = {"cut_01", "cut_02", "cut_03", "cut_04", "cut_05",
                                     "cut_06", "cut_07", "cut_08", "cut_09", "cut_10"};
const char* const k_hair_colours[] = {"dye_01", "dye_02", "dye_03", "dye_04", "dye_05",
                                      "dye_06", "dye_07", "dye_08", "dye_09", "dye_10"};
const char* const k_beards[] = {"beard_01", "beard_02", "beard_03", "beard_04", "beard_05", "beard_06"};
const char* const k_c_tops[] = {"top_01", "top_02", "top_03", "top_04", "top_05", "top_06"};
const char* const k_c_legs[] = {"legs_01", "legs_02", "legs_03", "legs_04"};
const char* const k_c_feet[] = {"feet_01", "feet_02", "feet_03", "feet_04"};
const char* const k_c_hats[] = {"hat_01", "hat_02", "hat_03"};
const char* const k_c_glasses[] = {"glasses_01", "glasses_02", "glasses_03"};
const char* const k_c_watches[] = {"watch_01", "watch_02"};
const sa_look_param k_citizen_look[] = {
    {"body.height", "body", SA_LOOK_NUMBER, 0.8, 1.2, 1.0, 0, 0, nullptr},
    {"body.build", "body", SA_LOOK_NUMBER, 0.0, 1.0, 0.5, 0, 0, nullptr},
    {"face.jaw", "face", SA_LOOK_MORPH, -1.0, 1.0, 0.0, 0, 0, nullptr},
    {"face.nose", "face", SA_LOOK_MORPH, -1.0, 1.0, 0.0, 0, 0, nullptr},
    {"face.eyes", "face", SA_LOOK_MORPH, -1.0, 1.0, 0.0, 0, 0, nullptr},
    {"face.brow", "face", SA_LOOK_MORPH, -1.0, 1.0, 0.0, 0, 0, nullptr},
    {"face.cheeks", "face", SA_LOOK_MORPH, -1.0, 1.0, 0.0, 0, 0, nullptr},
    {"face.mother", "face", SA_LOOK_CHOICE, 0, 0, 0, 0, 12, k_parents},
    {"face.father", "face", SA_LOOK_CHOICE, 0, 0, 0, 0, 12, k_parents},
    {"face.mix", "face", SA_LOOK_NUMBER, 0.0, 1.0, 0.5, 0, 0, nullptr},
    {"colour.skin", "colour", SA_LOOK_CHOICE, 0, 0, 0, 0, 10, k_skin_tones},
    {"colour.eyes", "colour", SA_LOOK_CHOICE, 0, 0, 0, 0, 8, k_eye_colours},
    {"hair.style", "hair", SA_LOOK_CHOICE, 0, 0, 0, 0, 10, k_hair_styles},
    {"hair.colour", "hair", SA_LOOK_CHOICE, 0, 0, 0, 0, 10, k_hair_colours},
    {"hair.highlight", "hair", SA_LOOK_CHOICE, 0, 0, 0, 0, 10, k_hair_colours},
    {"beard.style", "hair", SA_LOOK_CHOICE, 0, 0, 0, 0, 6, k_beards},
    {"beard.colour", "hair", SA_LOOK_CHOICE, 0, 0, 0, 0, 10, k_hair_colours},
    {"beard.density", "hair", SA_LOOK_NUMBER, 0.0, 1.0, 0.0, 0, 0, nullptr},
    {"outfit.top", "outfit", SA_LOOK_CHOICE, 0, 0, 0, 0, 6, k_c_tops},
    {"outfit.legs", "outfit", SA_LOOK_CHOICE, 0, 0, 0, 0, 4, k_c_legs},
    {"outfit.feet", "outfit", SA_LOOK_CHOICE, 0, 0, 0, 0, 4, k_c_feet},
    {"acc.hat", "accessory", SA_LOOK_CHOICE, 0, 0, 0, SA_LOOK_ALLOW_NONE, 3, k_c_hats},
    {"acc.glasses", "accessory", SA_LOOK_CHOICE, 0, 0, 0, SA_LOOK_ALLOW_NONE, 3, k_c_glasses},
    {"acc.watch", "accessory", SA_LOOK_CHOICE, 0, 0, 0, SA_LOOK_ALLOW_NONE, 2, k_c_watches},
};
const sa_look_param k_robot_look[] = {
    {"colour.paint", "colour", SA_LOOK_COLOR, 0, 0, 0, 0, 0, nullptr},
    {"acc.antenna", "accessory", SA_LOOK_CHOICE, 0, 0, 0, SA_LOOK_ALLOW_NONE, 2, k_antenna},
};

struct Model {
    const char* name;
    std::uint32_t flags;
    const sa_look_param* look;
    std::uint32_t look_count;
};
const Model k_models[] = {
    {"synth.human", SA_MODEL_CHARACTER, k_human_look, 13},
    {"synth.robot", SA_MODEL_CHARACTER, k_robot_look, 2},
    {"synth.crate", SA_MODEL_PROP, nullptr, 0},
    {"synth.citizen", SA_MODEL_CHARACTER, k_citizen_look, 24},
};

const sa_interior_info k_interiors[] = {
    {"apartment_03", SA_INTERIOR_STREAMED, 4, {{1200.f, 0.f, 3400.f}, 90.f}},
    {"garage_01", SA_INTERIOR_STREAMED | SA_INTERIOR_INSTANCED | SA_INTERIOR_RELOADS, 8, {{-2500.f, 0.f, 800.f}, 180.f}},
    {"office_07", SA_INTERIOR_PROPERTY, 12, {{4000.f, 0.f, -1500.f}, 0.f}},
    {"house_12", SA_INTERIOR_PROPERTY | SA_INTERIOR_STREAMED | SA_INTERIOR_MISSING, 6, {{0.f, 0.f, 9000.f}, 270.f}},
};

const Model* find_model(const char* name) {
    for (const auto& m : k_models)
        if (name && std::strcmp(m.name, name) == 0)
            return &m;
    return nullptr;
}
const sa_look_param* find_look(const Model* m, const char* key) {
    for (std::uint32_t i = 0; m && key && i < m->look_count; ++i)
        if (std::strcmp(m->look[i].key, key) == 0)
            return &m->look[i];
    return nullptr;
}

// ---- the application ----------------------------------------------------------------------------

struct LookValue {
    int type = 0;
    double number = 0;
    std::uint8_t rgb[3] = {};
    std::string choice; // empty = none
    bool has_choice = false;
};

struct Object {
    bool alive = false;
    const Model* model = nullptr;
    sa_transform t{};
    bool scripted = false;
    std::map<std::string, LookValue> look;
    float wander_heading = 0;
    std::uint64_t spawn_tick = 0; // SPAWN_ONLY looks may be set only during the spawn tick
};

struct Plugin {
    HMODULE module = nullptr;
    sa_plugin_api api{};
    std::string path;
};

struct App {
    // options
    bool headless = false, test_mode = false;
    bool mouse_script = false; // headless: scripted pointer, clicks, keys and text (UI demo)
    bool gpu = false;          // --gpu: headless on the hardware adapter (default: WARP)
    bool scripted_input = true; // --no-scripted-input: no F1 + "é" every 150 ticks in headless runs
    std::uint64_t ticks_to_run = 600, reload_every = 0;
    std::uint32_t seed = 1;
    std::string trace_path;
    std::vector<std::pair<std::wstring, std::string>> plugin_specs;

    // state
    std::mt19937 rng;
    std::uint64_t tick = 0;
    std::uint32_t serial = 0, last_serial = 0;
    std::vector<Object> objects; // index + 1 = sa_object; slots reused
    sa_transform player{{0.f, 0.f, 0.f}, 0.f};
    std::string player_interior;
    std::uint32_t player_instance = 0;
    std::map<std::string, int> interior_state; // 1 known, 2 loading (ticks left in load_ticks), 3 loaded
    std::map<std::string, int> load_ticks;
    std::vector<Plugin> plugins;
    sa_host_api host{};
    int in_tick = 0;
    std::uint32_t main_thread = 0;
    std::ofstream trace;
    std::uint64_t consumed_inputs = 0, culled = 0;

    // rendering
    HWND window = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain> swap;
    ComPtr<ID3D11Texture2D> target;
    ComPtr<ID3D11RenderTargetView> rtv;
    std::uint32_t width = 320, height = 180, size_w = 0; // size_w: set by --size
    std::uint64_t frame = 0;

    // input
    bool keys[256] = {};
    float move_right = 0, move_forward = 0;
    bool focused = true;

    void log(const std::string& m) {
        std::printf("[synthapp] %s\n", m.c_str());
        if (trace)
            trace << "{\"tick\":" << tick << ",\"log\":\"" << m << "\"}\n";
    }

    // -- objects --
    sa_object spawn(const char* model_name, const sa_transform& t, std::uint32_t flags) {
        const Model* m = find_model(model_name);
        if (!m || serial == 0)
            return 0;
        std::size_t i = 0;
        while (i < objects.size() && objects[i].alive)
            ++i; // lowest free index: ids are reused
        if (i == objects.size())
            objects.emplace_back();
        Object& o = objects[i];
        o = Object{};
        o.alive = true;
        o.model = m;
        o.t = t;
        o.scripted = (flags & SA_SPAWN_SCRIPTED) != 0;
        o.spawn_tick = tick;
        for (std::uint32_t k = 0; k < m->look_count; ++k) {
            const auto& p = m->look[k];
            LookValue v;
            v.type = p.type;
            v.number = p.def;
            if (p.type == SA_LOOK_CHOICE && !(p.flags & SA_LOOK_ALLOW_NONE)) {
                v.choice = p.choices[0];
                v.has_choice = true;
            }
            o.look[p.key] = v;
        }
        return static_cast<sa_object>(i + 1);
    }
    Object* get(sa_object id) {
        return (id >= 1 && id <= objects.size() && objects[id - 1].alive) ? &objects[id - 1] : nullptr;
    }
    void destroy(sa_object id, bool notify) {
        if (Object* o = get(id)) {
            o->alive = false;
            if (notify)
                for (auto& p : plugins)
                    if (p.api.on_object_destroyed)
                        p.api.on_object_destroyed(p.api.self, id);
        }
    }

    // -- world --
    void load_world() {
        serial = ++last_serial;
        std::uniform_real_distribution<float> pos(-3000.f, 3000.f);
        for (int i = 0; i < 4; ++i) { // the application's own NPCs
            sa_object id = spawn(i % 2 ? "synth.robot" : "synth.human", {{pos(rng), 0.f, pos(rng)}, 0.f}, 0);
            if (Object* o = get(id))
                o->wander_heading = static_cast<float>(i * 90);
        }
        for (auto& p : plugins)
            if (p.api.on_world_loaded)
                p.api.on_world_loaded(p.api.self, serial);
        log("world loaded " + std::to_string(serial));
    }
    void unload_world() {
        if (serial == 0)
            return;
        for (auto& p : plugins)
            if (p.api.on_world_unloading)
                p.api.on_world_unloading(p.api.self, serial);
        objects.clear(); // every object is gone; ids will be reused from 1
        log("world unloaded " + std::to_string(serial));
        serial = 0;
    }
    void reload_world() {
        unload_world();
        load_world();
    }

    // -- one fixed step --
    void step() {
        ++in_tick;
        ++tick;
        // Player: scripted square walk in headless mode, WASD in a window.
        if (headless) {
            const int phase = static_cast<int>((tick / 120) % 4);
            move_right = phase == 1 ? 1.f : phase == 3 ? -1.f : 0.f;
            move_forward = phase == 0 ? 1.f : phase == 2 ? -1.f : 0.f;
        } else {
            bool blocked = false;
            for (auto& p : plugins)
                blocked = blocked || (p.api.input_blocked && p.api.input_blocked(p.api.self, 1));
            move_right = blocked ? 0.f : float(keys['D'] - keys['A']);
            move_forward = blocked ? 0.f : float(keys['W'] - keys['S']);
        }
        const float speed = 500.f; // cm/s
        player.position.x += move_right * speed * float(k_dt);
        player.position.z += move_forward * speed * float(k_dt);
        if (move_right != 0 || move_forward != 0)
            player.yaw_deg = static_cast<float>(std::atan2(move_right, move_forward) * 180.0 / 3.14159265358979);
        // NPCs wander; scripted objects are left alone (the plugin drives them).
        for (auto& o : objects) {
            if (!o.alive || o.scripted)
                continue;
            o.wander_heading += 0.5f;
            const double r = o.wander_heading * 3.14159265358979 / 180.0;
            o.t.position.x += float(std::sin(r) * 100.0 * k_dt);
            o.t.position.z += float(std::cos(r) * 100.0 * k_dt);
            o.t.yaw_deg = std::fmod(o.wander_heading, 360.f);
        }
        // Culling: the application destroys far scripted objects on its own initiative.
        for (std::size_t i = 0; i < objects.size(); ++i) {
            const auto& o = objects[i];
            if (o.alive && o.scripted) {
                const float dx = o.t.position.x - player.position.x, dz = o.t.position.z - player.position.z;
                if (dx * dx + dz * dz > k_cull_distance_cm * k_cull_distance_cm) {
                    ++culled;
                    destroy(static_cast<sa_object>(i + 1), true);
                }
            }
        }
        // Streaming.
        for (auto& [name, left] : load_ticks)
            if (left > 0 && --left == 0)
                interior_state[name] = 3;
        // Scripted input in headless mode: F1 down/up and a typed character.
        if (headless && scripted_input && tick % 150 == 75) {
            dispatch_input(SA_INPUT_KEY_DOWN, VK_F1, nullptr);
            dispatch_input(SA_INPUT_CHAR, 0, "\xC3\xA9");
            dispatch_input(SA_INPUT_KEY_UP, VK_F1, nullptr);
        }
        // Scripted pointer (--mouse-script), every 300 ticks, in render-target pixels (320x180).
        if (headless && mouse_script) {
            switch (tick % 300) {
            case 120: dispatch_input(SA_INPUT_MOUSE_MOVE, 0, nullptr, 40, 40); break;
            case 125:
                dispatch_input(SA_INPUT_MOUSE_DOWN, 0, nullptr, 40, 40, 1);
                dispatch_input(SA_INPUT_MOUSE_UP, 0, nullptr, 40, 40, 1);
                break;
            case 130:
                dispatch_input(SA_INPUT_KEY_DOWN, 'H', nullptr);
                dispatch_input(SA_INPUT_CHAR, 0, "h");
                dispatch_input(SA_INPUT_KEY_UP, 'H', nullptr);
                break;
            case 135:
                dispatch_input(SA_INPUT_KEY_DOWN, VK_ESCAPE, nullptr);
                dispatch_input(SA_INPUT_KEY_UP, VK_ESCAPE, nullptr);
                break;
            case 140: dispatch_input(SA_INPUT_MOUSE_MOVE, 0, nullptr, 250, 140); break;
            case 145:
                dispatch_input(SA_INPUT_MOUSE_DOWN, 0, nullptr, 300, 90, 1);
                dispatch_input(SA_INPUT_MOUSE_UP, 0, nullptr, 300, 90, 1);
                break;
            case 150: dispatch_input(SA_INPUT_MOUSE_MOVE, 0, nullptr, 316, 90); break;
            default: break;
            }
        }
        for (auto& p : plugins)
            if (p.api.on_tick)
                p.api.on_tick(p.api.self, k_dt);
        render();
        if (reload_every && tick % reload_every == 0)
            reload_world();
        if (trace && tick % 60 == 0) {
            std::size_t alive = 0, scripted = 0;
            for (const auto& o : objects) {
                alive += o.alive;
                scripted += o.alive && o.scripted;
            }
            trace << "{\"tick\":" << tick << ",\"serial\":" << serial << ",\"player\":[" << player.position.x << ","
                  << player.position.z << "],\"interior\":\"" << player_interior << "\",\"objects\":" << alive
                  << ",\"scripted\":" << scripted << "}\n";
        }
        --in_tick;
    }

    void dispatch_input(int type, std::uint32_t vk, const char* utf8, int x = 0, int y = 0, int button = 0,
                        int wheel = 0) {
        sa_input in{};
        in.type = type;
        in.vk = vk;
        in.x = x;
        in.y = y;
        in.button = button;
        in.wheel = wheel;
        in.time_s = tick * k_dt;
        if (utf8)
            strncpy_s(in.utf8, utf8, _TRUNCATE);
        for (auto& p : plugins)
            if (p.api.on_input && p.api.on_input(p.api.self, &in)) {
                ++consumed_inputs;
                return; // consumed: gameplay does not see it
            }
        if (type == SA_INPUT_KEY_DOWN && vk < 256)
            keys[vk] = true;
        if (type == SA_INPUT_KEY_UP && vk < 256)
            keys[vk] = false;
    }

    // -- rendering --
    bool create_device(bool hardware) {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
        const D3D_DRIVER_TYPE type = hardware ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP;
        if (window) {
            DXGI_SWAP_CHAIN_DESC sd{};
            sd.BufferCount = 2;
            sd.BufferDesc.Width = width;
            sd.BufferDesc.Height = height;
            sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sd.OutputWindow = window;
            sd.SampleDesc.Count = 1;
            sd.Windowed = TRUE;
            sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, type, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 1,
                                                     D3D11_SDK_VERSION, &sd, &swap, &device, nullptr, &context)))
                return false;
            swap->GetBuffer(0, IID_PPV_ARGS(&target));
        } else {
            if (FAILED(D3D11CreateDevice(nullptr, type, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 1,
                                         D3D11_SDK_VERSION, &device, nullptr, &context)))
                return false;
            D3D11_TEXTURE2D_DESC td{};
            td.Width = width;
            td.Height = height;
            td.MipLevels = td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.BindFlags = D3D11_BIND_RENDER_TARGET;
            if (FAILED(device->CreateTexture2D(&td, nullptr, &target)))
                return false;
        }
        if (FAILED(device->CreateRenderTargetView(target.Get(), nullptr, &rtv)))
            return false;
        for (auto& p : plugins)
            if (p.api.on_device)
                p.api.on_device(p.api.self, SA_DEVICE_CREATED, device.Get());
        return true;
    }
    void release_device() {
        for (auto& p : plugins)
            if (p.api.on_device)
                p.api.on_device(p.api.self, SA_DEVICE_LOST, nullptr);
        if (context)
            context->ClearState();
        rtv.Reset();
        target.Reset();
        swap.Reset();
        context.Reset();
        device.Reset();
    }
    void render() {
        if (!device)
            return;
        const float sky[4] = {0.35f, 0.55f, 0.8f, 1.f};
        context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        context->ClearRenderTargetView(rtv.Get(), sky);
        sa_render_info r{device.Get(), context.Get(), rtv.Get(), width, height, DXGI_FORMAT_B8G8R8A8_UNORM, ++frame};
        for (auto& p : plugins)
            if (p.api.on_render)
                p.api.on_render(p.api.self, &r);
        if (swap)
            swap->Present(1, 0);
        else
            context->Flush();
    }

    // -- plugins --
    bool load_plugins() {
        for (const auto& [path, args] : plugin_specs) {
            const std::filesystem::path p(path);
            if (!p.is_absolute()) {
                std::fprintf(stderr, "plugin path must be absolute: %ls\n", path.c_str());
                return false;
            }
            Plugin pl;
            pl.path = p.string();
            pl.module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!pl.module) {
                std::fprintf(stderr, "cannot load plugin %ls (error %lu)\n", path.c_str(), GetLastError());
                return false;
            }
            auto init = reinterpret_cast<sa_plugin_init_fn>(reinterpret_cast<void*>(GetProcAddress(pl.module, SA_PLUGIN_INIT_SYMBOL)));
            // Register before init so that callbacks raised during init (test mode) reach it.
            plugins.push_back(pl);
            if (!init || init(&host, args.c_str(), &plugins.back().api) != 0) {
                std::fprintf(stderr, "plugin init failed: %s\n", pl.path.c_str());
                plugins.pop_back();
                FreeLibrary(pl.module);
                return false;
            }
            log("plugin loaded: " + std::filesystem::path(pl.path).filename().string());
        }
        return true;
    }
    void unload_plugins() {
        for (auto it = plugins.rbegin(); it != plugins.rend(); ++it)
            if (it->api.on_shutdown)
                it->api.on_shutdown(it->api.self);
        auto copy = std::move(plugins);
        plugins.clear();
        for (auto it = copy.rbegin(); it != copy.rend(); ++it)
            FreeLibrary(it->module);
    }

    void init_host_api();
};

App* g_app = nullptr;
App& A(void* h) { return *static_cast<App*>(h); }

void App::init_host_api() {
    host.version = SA_PLUGIN_API_VERSION;
    host.host = this;
    host.time_seconds = [](void* h) { return A(h).tick * k_dt; };
    host.log = [](void* h, const char* m) { A(h).log(m ? m : ""); };
    host.main_thread_id = [](void* h) { return A(h).main_thread; };
    host.render_thread_id = [](void* h) { return A(h).main_thread; };
    host.world_serial = [](void* h) { return A(h).serial; };
    host.spawn = [](void* h, const char* model, const sa_transform* t, std::uint32_t flags) -> sa_object {
        return t ? A(h).spawn(model, *t, flags) : 0;
    };
    host.set_transform = [](void* h, sa_object o, const sa_transform* t) -> int {
        Object* obj = A(h).get(o);
        if (!obj || !t)
            return -1;
        obj->t = *t;
        return 0;
    };
    host.destroy = [](void* h, sa_object o) { A(h).destroy(o, false); };
    host.exists = [](void* h, sa_object o) -> int { return A(h).get(o) != nullptr; };
    host.model_count = [](void*) -> std::uint32_t { return static_cast<std::uint32_t>(std::size(k_models)); };
    host.model_name = [](void*, std::uint32_t i) -> const char* { return i < std::size(k_models) ? k_models[i].name : nullptr; };
    host.model_flags = [](void*, const char* m) -> std::uint32_t {
        const Model* md = find_model(m);
        return md ? md->flags : 0u;
    };
    host.look_param_count = [](void*, const char* m) -> std::uint32_t {
        const Model* md = find_model(m);
        return md ? md->look_count : 0u;
    };
    host.look_param = [](void*, const char* m, std::uint32_t i) -> const sa_look_param* {
        const Model* md = find_model(m);
        return (md && i < md->look_count) ? &md->look[i] : nullptr;
    };
    host.set_look = [](void* h, sa_object o, const char* key, const sa_look_value* v) -> int {
        Object* obj = A(h).get(o);
        const sa_look_param* p = obj ? find_look(obj->model, key) : nullptr;
        if (!p || !v)
            return -1;
        if (v->type != p->type)
            return -2;
        if ((p->type == SA_LOOK_NUMBER || p->type == SA_LOOK_MORPH) &&
            !(std::isfinite(v->number) && v->number >= p->min && v->number <= p->max))
            return -2;
        if (p->type == SA_LOOK_CHOICE) {
            bool ok = v->choice == nullptr && (p->flags & SA_LOOK_ALLOW_NONE);
            for (std::uint32_t i = 0; v->choice && i < p->choice_count; ++i)
                ok = ok || std::strcmp(v->choice, p->choices[i]) == 0;
            if (!ok)
                return -2;
        }
        if ((p->flags & SA_LOOK_SPAWN_ONLY) && obj->spawn_tick != A(h).tick)
            return -3;
        LookValue& lv = obj->look[key];
        lv.type = p->type;
        lv.number = v->number;
        std::memcpy(lv.rgb, v->rgb, 3);
        lv.has_choice = v->choice != nullptr;
        lv.choice = v->choice ? v->choice : "";
        return 0;
    };
    host.get_look = [](void* h, sa_object o, const char* key, sa_look_value* out) -> int {
        Object* obj = A(h).get(o);
        if (!obj || !key || !out)
            return -1;
        auto it = obj->look.find(key);
        if (it == obj->look.end())
            return -1;
        out->type = it->second.type;
        out->number = it->second.number;
        std::memcpy(out->rgb, it->second.rgb, 3);
        out->choice = it->second.has_choice ? it->second.choice.c_str() : nullptr;
        return 0;
    };
    host.player_transform = [](void* h, sa_transform* out) -> int {
        if (!out || A(h).serial == 0)
            return -1;
        *out = A(h).player;
        return 0;
    };
    host.player_input = [](void* h, float* r, float* f, int* focused) {
        *r = A(h).move_right;
        *f = A(h).move_forward;
        *focused = A(h).focused ? 1 : 0;
    };
    host.player_model = [](void*) -> const char* { return "synth.human"; };
    host.interior_count = [](void*) -> std::uint32_t { return 4; };
    host.interior = [](void*, std::uint32_t i) -> const sa_interior_info* { return i < 4 ? &k_interiors[i] : nullptr; };
    host.load_interior = [](void* h, const char* name) -> int {
        for (const auto& in : k_interiors)
            if (name && std::strcmp(in.name, name) == 0) {
                if (in.flags & SA_INTERIOR_MISSING)
                    return -2;
                if (A(h).interior_state[name] != 3) {
                    A(h).interior_state[name] = 2;
                    A(h).load_ticks[name] = 3;
                }
                return 0;
            }
        return -1;
    };
    host.unload_interior = [](void* h, const char* name) {
        if (name && A(h).player_interior != name) {
            A(h).interior_state[name] = 1;
            A(h).load_ticks[name] = 0;
        }
    };
    host.interior_state = [](void* h, const char* name) -> int {
        for (const auto& in : k_interiors)
            if (name && std::strcmp(in.name, name) == 0) {
                if (in.flags & SA_INTERIOR_MISSING)
                    return -1;
                if (!(in.flags & SA_INTERIOR_STREAMED))
                    return 3;
                const int s = A(h).interior_state[name];
                return s == 0 ? 1 : s;
            }
        return 0;
    };
    host.move_player = [](void* h, const char* name, std::uint32_t instance, const sa_transform* at) -> int {
        App& a = A(h);
        const sa_interior_info* target = nullptr;
        if (name && *name) {
            for (const auto& in : k_interiors)
                if (std::strcmp(in.name, name) == 0)
                    target = &in;
            if (!target)
                return -1;
            if (a.host.interior_state(h, name) != 3)
                return -2;
        }
        if (target && (target->flags & SA_INTERIOR_RELOADS))
            a.reload_world(); // this interior is a separate world
        a.player_interior = target ? target->name : "";
        a.player_instance = target ? instance : 0;
        if (at)
            a.player = *at;
        a.log(std::string("player moved to ") + (target ? target->name : "exterior"));
        return 0;
    };
    host.player_interior = [](void* h, std::uint32_t* instance) -> const char* {
        if (instance)
            *instance = A(h).player_instance;
        return A(h).player_interior.empty() ? nullptr : A(h).player_interior.c_str();
    };
    host.test_step = [](void* h, std::uint32_t n) -> int {
        App& a = A(h);
        if (!a.test_mode || a.in_tick)
            return -1;
        for (std::uint32_t i = 0; i < n; ++i)
            a.step();
        return 0;
    };
    host.test_reload_world = [](void* h) -> int {
        if (!A(h).test_mode || A(h).in_tick)
            return -1;
        A(h).reload_world();
        return 0;
    };
    host.test_unload_world = [](void* h) -> int {
        if (!A(h).test_mode || A(h).in_tick || A(h).serial == 0)
            return -1;
        A(h).unload_world();
        return 0;
    };
    host.test_load_world = [](void* h) -> int {
        if (!A(h).test_mode || A(h).in_tick || A(h).serial != 0)
            return -1;
        A(h).load_world();
        return 0;
    };
    host.test_render = [](void* h, std::uint32_t n) -> int {
        if (!A(h).test_mode)
            return -1;
        for (std::uint32_t i = 0; i < n; ++i)
            A(h).render();
        return 0;
    };
    host.test_device_loss = [](void* h) -> int {
        if (!A(h).test_mode)
            return -1;
        A(h).release_device();
        return A(h).create_device(false) ? 0 : -1;
    };
}

std::string utf8(const std::wstring& w) {
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(std::size_t(n > 0 ? n : 0), static_cast<char>(0));
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    App* a = g_app;
    switch (msg) {
    case WM_KEYDOWN:
    case WM_KEYUP:
        if (a)
            a->dispatch_input(msg == WM_KEYDOWN ? SA_INPUT_KEY_DOWN : SA_INPUT_KEY_UP, static_cast<std::uint32_t>(wp), nullptr);
        return 0;
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
        if (a) {
            const int x = static_cast<short>(LOWORD(lp)), y = static_cast<short>(HIWORD(lp));
            const int type = msg == WM_MOUSEMOVE                                ? SA_INPUT_MOUSE_MOVE
                             : (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN) ? SA_INPUT_MOUSE_DOWN
                                                                                : SA_INPUT_MOUSE_UP;
            const int button = (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) ? 2 : (msg == WM_MOUSEMOVE ? 0 : 1);
            a->dispatch_input(type, 0, nullptr, x, y, button);
        }
        return 0;
    case WM_MOUSEWHEEL:
        if (a) {
            POINT p{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            ScreenToClient(hwnd, &p);
            a->dispatch_input(SA_INPUT_WHEEL, 0, nullptr, p.x, p.y, 0, GET_WHEEL_DELTA_WPARAM(wp));
        }
        return 0;
    case WM_CHAR:
        if (a && wp >= 0x20 && !(wp >= 0xD800 && wp <= 0xDFFF)) {
            const wchar_t w[2] = {static_cast<wchar_t>(wp), 0};
            char u[8] = {};
            WideCharToMultiByte(CP_UTF8, 0, w, 1, u, sizeof(u) - 1, nullptr, nullptr);
            a->dispatch_input(SA_INPUT_CHAR, 0, u);
        }
        return 0;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        if (a)
            a->focused = msg == WM_SETFOCUS;
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

} // namespace


int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);

    App app;
    g_app = &app;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        auto next = [&]() -> std::wstring { return i + 1 < argc ? argv[++i] : L""; };
        if (a == L"--headless")
            app.headless = true;
        else if (a == L"--test-mode")
            app.test_mode = true;
        else if (a == L"--mouse-script")
            app.mouse_script = true;
        else if (a == L"--gpu")
            app.gpu = true;
        else if (a == L"--no-scripted-input")
            app.scripted_input = false;
        else if (a == L"--size") { // render-target size, e.g. 1280x720 (window client area or headless target)
            const std::wstring v = next();
            const auto x = v.find(L'x');
            const unsigned long w = std::wcstoul(v.c_str(), nullptr, 10);
            const unsigned long h = x == std::wstring::npos ? 0 : std::wcstoul(v.c_str() + x + 1, nullptr, 10);
            if (w < 64 || h < 64 || w > 7680 || h > 4320) {
                std::fprintf(stderr, "bad --size: %ls\n", v.c_str());
                return 2;
            }
            app.width = app.size_w = static_cast<std::uint32_t>(w);
            app.height = static_cast<std::uint32_t>(h);
        }
        else if (a == L"--ticks")
            app.ticks_to_run = std::wcstoull(next().c_str(), nullptr, 10);
        else if (a == L"--seed")
            app.seed = static_cast<std::uint32_t>(std::wcstoul(next().c_str(), nullptr, 10));
        else if (a == L"--reload-every")
            app.reload_every = std::wcstoull(next().c_str(), nullptr, 10);
        else if (a == L"--trace")
            app.trace_path = std::filesystem::path(next()).string();
        else if (a == L"--plugin")
            app.plugin_specs.emplace_back(next(), "");
        else if (a == L"--plugin-args" && !app.plugin_specs.empty())
            app.plugin_specs.back().second = utf8(next()); // lossless (not the ANSI code page)
        else {
            std::fprintf(stderr, "unknown argument: %ls\n", a.c_str());
            return 2;
        }
    }
    app.rng.seed(app.seed);
    app.main_thread = GetCurrentThreadId();
    if (!app.trace_path.empty())
        app.trace.open(app.trace_path, std::ios::trunc);
    app.init_host_api();

    if (!app.headless) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = wndproc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"SynthAppWindow";
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
        if (app.size_w == 0) {
            app.width = 960;
            app.height = 540;
        }
        RECT r{0, 0, static_cast<LONG>(app.width), static_cast<LONG>(app.height)};
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX), FALSE);
        app.window = CreateWindowW(wc.lpszClassName, L"SynthApp (synthetic MSix validation host)",
                                   WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX), CW_USEDEFAULT, CW_USEDEFAULT,
                                   r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        ShowWindow(app.window, SW_SHOW);
    }
    if (!app.create_device(!app.headless || app.gpu) && !app.create_device(false)) {
        std::fputs("cannot create a D3D11 device\n", stderr);
        return 3;
    }
    app.load_world();
    if (!app.load_plugins())
        return 4;
    // Plugins loaded after the device exists learn about it now.
    for (auto& p : app.plugins)
        if (p.api.on_device)
            p.api.on_device(p.api.self, SA_DEVICE_CREATED, app.device.Get());

    if (app.headless) {
        for (std::uint64_t i = 0; i < app.ticks_to_run; ++i)
            app.step();
    } else {
        MSG msg{};
        LARGE_INTEGER f, last, now;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&last);
        while (msg.message != WM_QUIT) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            QueryPerformanceCounter(&now);
            if (double(now.QuadPart - last.QuadPart) / double(f.QuadPart) >= k_dt) {
                last = now;
                app.step();
            } else {
                Sleep(1);
            }
        }
    }
    std::printf("[synthapp] summary ticks=%llu serial=%u culled=%llu consumed_inputs=%llu\n",
                static_cast<unsigned long long>(app.tick), app.serial, static_cast<unsigned long long>(app.culled),
                static_cast<unsigned long long>(app.consumed_inputs));
    app.unload_plugins();
    app.release_device();
    app.unload_world();
    g_app = nullptr;
    return 0;
}
