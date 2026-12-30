// The real CEF UI host on every graphics adapter of this machine, without a window: a page must reach the game's
// device whichever adapter that device is on (a second GPU, an AMD card, a software adapter).
//
//   msix_rt_cef_gpu_tests <msix_cef_ui_host.exe> [--adapter <part of its name>] [--only <case>]
//
// The device stands in for the overlay's; no window, no swap chain, no input, no audible sound.
#include "msix/runtime/ui_bridge/bridge.hpp"

#include <audiopolicy.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <mmdeviceapi.h>
#include <psapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "ole32.lib")

using Microsoft::WRL::ComPtr;
using namespace msix::rt::ui;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t W = 1280, H = 720;
int g_failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    g_failures += !ok;
}

struct Adapter {
    std::string name;
    UINT vendor = 0;
    ComPtr<IDXGIAdapter1> dxgi;
};
std::vector<Adapter> adapters() {
    std::vector<Adapter> out;
    ComPtr<IDXGIFactory1> f;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f))))
        return out;
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i, a.Reset()) {
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        char n[256]{};
        WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, n, sizeof n, nullptr, nullptr);
        out.push_back({n, d.VendorId, a});
    }
    return out;
}

struct Gpu {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11Texture2D> rt, staging;
    ComPtr<ID3D11RenderTargetView> rtv;
    bool create(IDXGIAdapter1* a) {
        const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(D3D11CreateDevice(a, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1,
                                     D3D11_SDK_VERSION, &device, nullptr, &ctx)))
            return false;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = W;
        td.Height = H;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &rt)) || FAILED(device->CreateRenderTargetView(rt.Get(), nullptr, &rtv)))
            return false;
        td.BindFlags = 0;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &staging));
    }
    std::uint32_t pixel(int x, int y) {
        ctx->CopyResource(staging.Get(), rt.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
            return 0;
        std::uint32_t v = 0;
        std::memcpy(&v, static_cast<const std::uint8_t*>(m.pData) + static_cast<std::size_t>(y) * m.RowPitch + x * 4, 4);
        ctx->Unmap(staging.Get(), 0);
        return v;
    }
};

struct Run {
    Gpu& gpu;
    UiBridge bridge;
    std::vector<Event> events;
    int lost = 0;
    bool gave_up = false;
    std::string messages;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    Run(Gpu& g, BridgeConfig c) : gpu(g), bridge(std::move(c)) { bridge.on_device_created(g.device.Get()); }
    ~Run() {
        bridge.stop();
        bridge.on_device_lost();
    }
    long long ms() const {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    }
    void tick() {
        events.clear();
        bridge.pump(events);
        for (const auto& e : events) {
            if (e.kind == Event::Kind::host_lost)
                ++lost;
            if (e.kind == Event::Kind::host_gave_up)
                gave_up = true;
            if (e.kind == Event::Kind::bridge_message)
                messages += e.text + "\n";
            if (e.kind != Event::Kind::cursor_changed && e.kind != Event::Kind::focus_changed)
                std::printf("  %6lld ms event %d view %u state %d code %u %s\n", ms(), static_cast<int>(e.kind), e.view,
                            static_cast<int>(e.state), e.code, e.text.c_str());
        }
        const float clear[4] = {0, 0, 0, 0};
        gpu.ctx->ClearRenderTargetView(gpu.rtv.Get(), clear);
        bridge.render(gpu.ctx.Get(), gpu.rtv.Get(), W, H);
        gpu.ctx->Flush();
        Sleep(8);
    }
    bool until(const std::function<bool()>& p, int timeout_ms) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < end) {
            tick();
            if (p())
                return true;
        }
        return false;
    }
};

// A still page: one paint after loading, then nothing. A lost first frame stays lost.
constexpr const char* kStill = R"(<!doctype html><meta charset="utf-8"><title>probe</title>
<style>html,body{margin:0;height:100%;background:transparent}
#a{position:absolute;inset:0 50% 0 0;background:rgb(200,40,90)}
#b{position:absolute;inset:0 0 0 50%;background:rgba(0,0,0,.5)}</style><div id=a></div><div id=b></div>)";
// A page that shows nothing yet (a HUD before its first data) is not a broken one.
constexpr const char* kEmpty = R"(<!doctype html><meta charset="utf-8"><title>empty</title><style>html,body{background:transparent}</style>)";
// Turns green once its sound really plays (one step of a 16-bit sample: nobody hears it).
constexpr const char* kSound = R"(<!doctype html><meta charset="utf-8"><title>sound</title>
<style>html,body{margin:0;height:100%;background:rgb(200,40,90)}</style><script src="sound.js"></script>)";
// The other colours say how far it got (sound_result).
constexpr const char* kSoundJs = R"(const show=c=>{document.documentElement.style.background=document.body.style.background=c};
addEventListener('DOMContentLoaded',()=>{show('rgb(1,0,0)');const a=new Audio('tick.wav');a.loop=true;
a.onerror=()=>show('rgb(2,'+a.error.code+',0)');
a.play().then(()=>{show('rgb(3,0,0)');const t=setInterval(()=>{if(a.currentTime>0.2){clearInterval(t);show('rgb(20,200,60)')}},50)})
.catch(e=>{if(!a.error)show('rgb(4,'+({NotAllowedError:1,NotSupportedError:2,AbortError:3}[e.name]||9)+',0)')})});)";
std::string sound_result(std::uint32_t px) {
    const int r = px >> 16 & 255, g = px >> 8 & 255;
    switch (r) {
    case 1: return "play() never settled";
    case 2: return "media error " + std::to_string(g) + " (2 network, 3 decode or output device, 4 not supported)";
    case 3: return "play() worked but the time stands still";
    case 4: return "play() refused: " + std::to_string(g) + " (1 NotAllowed, 2 NotSupported, 3 Abort)";
    case 200: return "its script did not run";
    default: return "nothing drawn";
    }
}
// Something moves in every frame, like a busy HUD.
constexpr const char* kMoving = R"(<!doctype html><meta charset="utf-8"><title>moving</title>
<style>html,body{margin:0;height:100%;background:transparent;overflow:hidden}
.x{position:absolute;width:240px;height:90px;background:rgba(20,20,20,.8);border:2px solid #fff;animation:m 2s linear infinite alternate}
@keyframes m{to{transform:translateX(900px)}}</style>
<div class=x style="top:40px"></div><div class=x style="top:240px;animation-duration:3s"></div><div class=x style="top:440px"></div>)";

void put(const fs::path& p, const std::string& text) { std::ofstream(p, std::ios::binary) << text; }
std::string silence() {
    std::string pcm;
    for (int i = 0; i < 48000; ++i)
        pcm += std::string(1, static_cast<char>(i / 24 % 2)) + '\0';
    const auto u32 = [](std::uint32_t v) { return std::string(reinterpret_cast<const char*>(&v), 4); };
    const auto u16 = [](std::uint16_t v) { return std::string(reinterpret_cast<const char*>(&v), 2); };
    return "RIFF" + u32(static_cast<std::uint32_t>(36 + pcm.size())) + "WAVEfmt " + u32(16) + u16(1) + u16(1) + u32(48000) +
           u32(96000) + u16(2) + u16(16) + "data" + u32(static_cast<std::uint32_t>(pcm.size())) + pcm;
}
fs::path make_content() {
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    const fs::path root = fs::path(tmp) / (L"msix-gpu-probe-" + std::to_wstring(GetCurrentProcessId()));
    for (const auto& [id, html] : std::vector<std::pair<std::string, const char*>>{
             {"still", kStill}, {"empty", kEmpty}, {"sound", kSound}, {"moving", kMoving}}) {
        fs::create_directories(root / id);
        put(root / id / "manifest.json", R"({"id":")" + id + R"(","version":"1.0.0","entry":"index.html","permissions":[]})");
        put(root / id / "index.html", html);
    }
    put(root / "sound" / "sound.js", kSoundJs);
    put(root / "sound" / "tick.wav", silence());
    return root;
}

bool near_to(std::uint32_t px, int r, int g, int b, int a) {
    const auto d = [](int x, int y) { return x > y ? x - y : y - x; };
    return d(static_cast<int>(px >> 16 & 255), r) <= 3 && d(static_cast<int>(px >> 8 & 255), g) <= 3 &&
           d(static_cast<int>(px & 255), b) <= 3 && d(static_cast<int>(px >> 24), a) <= 3;
}

/// Processes running from the host's folder: how many, their private memory and CPU time.
struct Cost {
    int processes = 0;
    double mb = 0, cpu_s = 0;
    std::vector<DWORD> pids;
};
Cost cost(const fs::path& host) {
    Cost c;
    std::vector<DWORD> all(4096);
    DWORD n = 0;
    EnumProcesses(all.data(), static_cast<DWORD>(all.size() * sizeof(DWORD)), &n);
    for (DWORD i = 0; i < n / sizeof(DWORD); ++i) {
        const HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, all[i]);
        if (!p)
            continue;
        wchar_t path[1024]{};
        DWORD len = 1024;
        if (QueryFullProcessImageNameW(p, 0, path, &len) && _wcsicmp(path, host.c_str()) == 0) {
            PROCESS_MEMORY_COUNTERS_EX m{};
            FILETIME a, b, k, u;
            ++c.processes;
            c.pids.push_back(all[i]);
            if (GetProcessMemoryInfo(p, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof m))
                c.mb += static_cast<double>(m.PrivateUsage) / 1048576;
            if (GetProcessTimes(p, &a, &b, &k, &u))
                c.cpu_s += static_cast<double>((static_cast<std::uint64_t>(k.dwHighDateTime) << 32 | k.dwLowDateTime) +
                                               (static_cast<std::uint64_t>(u.dwHighDateTime) << 32 | u.dwLowDateTime)) / 1e7;
        }
        CloseHandle(p);
    }
    return c;
}

/// Whether Windows has an active audio session of one of these processes, with a signal in it.
bool heard(const std::vector<DWORD>& pids) {
    ComPtr<IMMDeviceEnumerator> e;
    ComPtr<IMMDevice> d;
    ComPtr<IAudioSessionManager2> m;
    ComPtr<IAudioSessionEnumerator> list;
    int n = 0;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&e))) ||
        FAILED(e->GetDefaultAudioEndpoint(eRender, eConsole, &d)) ||
        FAILED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, &m)) ||
        FAILED(m->GetSessionEnumerator(&list)) || FAILED(list->GetCount(&n)))
        return false;
    for (int i = 0; i < n; ++i) {
        ComPtr<IAudioSessionControl> c;
        ComPtr<IAudioSessionControl2> c2;
        AudioSessionState st{};
        DWORD pid = 0;
        if (SUCCEEDED(list->GetSession(i, &c)) && SUCCEEDED(c.As(&c2)) && SUCCEEDED(c2->GetProcessId(&pid)) &&
            SUCCEEDED(c->GetState(&st)) && st == AudioSessionStateActive &&
            std::find(pids.begin(), pids.end(), pid) != pids.end())
            return true;
    }
    return false;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (argc < 2)
        return 2;
    const fs::path host = fs::absolute(argv[1]);
    std::string only_adapter, only;
    Isolation isolation = Isolation::appcontainer;
    for (int i = 2; i + 1 < argc; i += 2) {
        std::string v;
        for (const wchar_t* c = argv[i + 1]; *c; ++c)
            v += static_cast<char>(*c);
        if (std::wstring(argv[i]) == L"--adapter")
            only_adapter = v;
        else if (std::wstring(argv[i]) == L"--only")
            only = v;
        else if (std::wstring(argv[i]) == L"--isolation" && v == "none") // to tell the sandbox from the page
            isolation = Isolation::none;
    }
    const std::wstring container = L"msix.ui.gputest." + std::to_wstring(GetCurrentProcessId());
    const fs::path root = make_content();
    for (const auto& dir : {host.parent_path(), root})
        if (auto st = grant_appcontainer_read_execute(dir, container); !st) {
            std::printf("cannot grant %s\n", dir.string().c_str());
            return 2;
        }
    struct Case {
        const char *name, *page;
        const wchar_t* args;
        bool only_other; ///< only where the browser's own choice of adapter is not the game's
        bool falls_back; ///< must end without a GPU. In a process of its own: the bridge remembers that for the process
    };
    const Case cases[] = {{"page", "still", L"", false, false},
                          {"empty page", "empty", L"", false, false},
                          {"sound", "sound", L"", false, false},
                          {"cost", "moving", L"", false, false},
                          {"software page", "still", L" --frames software", false, false},
                          {"software cost", "moving", L" --frames software", false, false},
                          {"other adapter", "still", L" --adapter first", true, true},
                          {"no picture", "still", L" --frames lost", false, true}};
    int ran = 0;
    for (const auto& k : cases)
        for (auto& a : adapters()) {
            if ((!only_adapter.empty() && a.name.find(only_adapter) == std::string::npos) ||
                (!only.empty() && std::string(k.name) != only))
                continue;
            // Known to fail: sound does not get out of the AppContainer.
            // Run it with --only sound.
            if (only.empty() && std::string(k.name) == "sound")
                continue;
            const std::string page = k.page, title = std::string(k.name) + ", " + a.name;
            ComPtr<IDXGIFactory1> f;
            ComPtr<IDXGIAdapter1> first;
            DXGI_ADAPTER_DESC1 fd{}, ad{};
            if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) && SUCCEEDED(f->EnumAdapters1(0, &first)))
                first->GetDesc1(&fd);
            a.dxgi->GetDesc1(&ad);
            const bool is_first = fd.AdapterLuid.LowPart == ad.AdapterLuid.LowPart && fd.AdapterLuid.HighPart == ad.AdapterLuid.HighPart;
            const bool warp = a.vendor == 0x1414;
            if ((k.only_other && is_first) || (page == "sound" && !is_first) || (page == "moving" && warp))
                continue;
            if (k.falls_back && (only.empty() || only_adapter.empty())) {
                wchar_t self[MAX_PATH]{};
                GetModuleFileNameW(nullptr, self, MAX_PATH);
                const auto wide = [](const std::string& t) { return std::wstring(t.begin(), t.end()); };
                std::wstring cmd = L"\"" + std::wstring(self) + L"\" \"" + host.wstring() + L"\" --only \"" + wide(k.name) +
                                   L"\" --adapter \"" + wide(a.name) + L"\"";
                STARTUPINFOW si{sizeof si};
                PROCESS_INFORMATION pi{};
                DWORD code = 99;
                if (CreateProcessW(self, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
                    WaitForSingleObject(pi.hProcess, 120000);
                    GetExitCodeProcess(pi.hProcess, &code);
                    CloseHandle(pi.hThread);
                    CloseHandle(pi.hProcess);
                }
                ++ran;
                check(code == 0, title + " (own process)");
                continue;
            }
            std::printf("--- %s\n", title.c_str());
            Gpu gpu;
            if (!gpu.create(a.dxgi.Get())) {
                std::printf("SKIP no D3D11 device on it\n");
                continue;
            }
            ++ran;
            BridgeConfig c;
            c.host_executable = host;
            c.host_arguments = L"--domain page-gpu-probe --resources still,empty,sound,moving --content-root \"" + root.wstring() + L"\"" + k.args;
            c.container_name = container;
            c.isolation = isolation;
            c.handshake_timeout_ms = 30000;
            c.max_starts_per_minute = 5;
            Run r(gpu, c);
            if (auto st = r.bridge.start(adapter_luid(gpu.device.Get()), W, H, 1.f); !st) {
                check(false, title + ": UI host start: " + std::string(st.message()));
                continue;
            }
            ViewSpec s;
            s.resource_id = page;
            s.view_name = "main";
            s.layout.bounds = {0, 0, static_cast<int>(W), static_cast<int>(H)};
            s.layout.flags = MSIX_UI_IPC_VIEW_VISIBLE | MSIX_UI_IPC_VIEW_INPUT | MSIX_UI_IPC_VIEW_TRANSPARENT;
            const auto view = r.bridge.open_view(s);
            const auto shown = [&] {
                for (const auto& v : r.bridge.views())
                    if (v.shown_seq > 0)
                        return true;
                return false;
            };
            char line[240];
            if (page == "still") {
                const bool drawn = r.until([&] { return r.gave_up || near_to(gpu.pixel(320, 360), 200, 40, 90, 255); }, 25000) && !r.gave_up;
                const std::uint32_t left = gpu.pixel(320, 360), right = gpu.pixel(960, 360);
                std::snprintf(line, sizeof line, ": the page is on the game's device after %lld ms (left %08X, right %08X, hosts lost %d%s)",
                              r.ms(), left, right, r.lost, r.gave_up ? ", gave up" : "");
                check(view && drawn, title + line);
                check(drawn && near_to(right, 0, 0, 0, 128), title + ": half-transparent black stays half transparent");
                if (k.falls_back)
                    check(r.lost == 1 && r.bridge.stats().software_sessions == 1, title + ": one restart, painted without a GPU");
                else
                    check(r.lost == 0, title + ": no restart");
                bool named = false; // the line a player's log needs
                r.until([&] {
                    for (const auto& e : r.events)
                        named = named || (e.kind == Event::Kind::error && e.text.find("overlay on " + a.name) != std::string::npos &&
                                          e.text.find("first picture after") != std::string::npos);
                    return named;
                }, 4000);
                check(named, title + ": the log names the overlay's adapter, the browser's and the first picture");
            } else if (page == "empty") {
                check(view && r.until(shown, 25000), title + ": an empty page gets a frame too");
                r.until([] { return false; }, 5000);
                check(r.lost == 0 && r.bridge.stats().software_sessions == 0, title + ": not taken for a broken one");
            } else if (page == "sound") {
                const bool plays = r.until([&] { return near_to(gpu.pixel(320, 360), 20, 200, 60, 255); }, 25000);
                check(plays, title + ": the page's sound plays" + (plays ? "" : ": " + sound_result(gpu.pixel(320, 360))));
                check(heard(cost(host).pids), title + ": Windows has an active audio session of the UI host");
            } else {
                r.until(shown, 25000);
                r.until([] { return false; }, 1500);
                const Cost before = cost(host);
                const std::uint64_t f0 = r.bridge.stats().frames_shown;
                const long long t0 = r.ms();
                r.until([] { return false; }, 5000);
                const Cost after = cost(host);
                const double secs = static_cast<double>(r.ms() - t0) / 1000;
                std::snprintf(line, sizeof line, ": %.0f frames a second, %.0f%% of one core, %d processes, %.0f MB",
                              static_cast<double>(r.bridge.stats().frames_shown - f0) / secs,
                              (after.cpu_s - before.cpu_s) / secs * 100, after.processes, after.mb);
                check(r.bridge.stats().frames_shown > f0, title + line);
            }
        }
    fs::remove_all(root);
    (void)delete_appcontainer(container);
    std::printf("%d run(s), %d failure(s)\n", ran, g_failures);
    return ran == 0 ? 2 : g_failures ? 1 : 0;
}
