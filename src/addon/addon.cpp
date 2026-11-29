// FrameWarp ReShade add-on: captures Streamline camera/depth/HUD-less/UI data and the backbuffer
// into shared slots, launches FrameWarpPresenter, and exposes settings/status in the ReShade overlay.
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>
#include "addon/camera_search.hpp"
#include "addon/producer.hpp"
#include "addon/fault_log.hpp"
#include "addon/game_probe.hpp"
#include "addon/streamline_hooks.hpp"
#include "addon/ngx_hooks.hpp"
#include "addon/ffx_hooks.hpp"
#include "addon/depth_choice.hpp"
#include "addon/ui_probe.hpp"
#include "addon/mv_probe.hpp"
#include "addon/ui_layer.hpp"
#include "addon/shader_scan.hpp"
#include "addon/hud_learn.hpp"
#include "addon/reshade_feed.hpp"
#include "addon/output_effects.hpp"
#include "addon/frame_cap.hpp"
#include "shared/dev_keys.hpp"
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <shlobj.h>
#include <exdisp.h>
#include <shldisp.h>
#include <servprov.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <atomic>
#include <thread>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <vector>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include "addon/diag.hpp"

using namespace reshade::api;

namespace {
std::unique_ptr<fw::Producer> g_producer;
// The producer outlives everything at exit: the hooks stay in the game's code, and the game's DLSS / FSR
// may still call them while it shuts down (FSR reconfigures its swapchain then) - writing into a producer
// already destroyed crashed the game on exit. (Destroyed first, this lets the producer go without deleting it;
// the process is ending anyway.)
struct KeepProducerAtExit { ~KeepProducerAtExit() { (void)g_producer.release(); } } g_keep_producer_at_exit;
HMODULE g_module = nullptr;
std::atomic<bool> g_presenter_launched{false};
HANDLE g_presenter_process = nullptr;
std::wstring g_presenter_path;

std::uint32_t to_dxgi_color_space(color_space cs) {
    switch (cs) {
        case color_space::scrgb: return 1;       // DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
        case color_space::hdr10_pq: return 12;   // DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
        case color_space::hdr10_hlg: return 18;  // DXGI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020
        default: return 0;                       // DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
    }
}

// (development, [FrameWarp] InProcessPresenter=1 in ReShade.ini, Direct3D 12 games: the whole presenter inside the game -
// FrameWarpPresenter.dll on a thread of the add-on, on the game's own device. Taking frames in got cheaper (Armored Core
// VI, Show original 51 -> ~63 fps), but the warp lost its realtime priority over the game - one process: its presents
// missed refreshes and the game's frames queued (Cyberpunk 2077, 2026-10-27: ~60 pictures a second on screen, the camera
// ~100 ms behind, against ~0 out of process). The intake alone inside the game, beside the exe's warp (ShadowIntake=1),
// cost more than the exe's own: ~8.5 ms a game frame under the warp's interruptions, AC6 38.5 -> 29 fps - the cost is
// sharing the GPU with the realtime warp, not the second process.
// Once per game run: when it ends, or did not start, FrameWarpPresenter.exe takes over)
std::atomic<bool> g_in_process_running{false}, g_in_process_used{false};
// (the intake in the game, dev/PLAN_intake_in_game.md 2c - [FrameWarp] IntakeInGame=1, development: FrameWarpPresenter.dll inside the
// game takes the frames in on the game's own queue beside FrameWarpPresenter.exe, which then only warps; the DLL is handed the queue
// the game presents on at each present)
using GameQueueFn = void (*)(ID3D12CommandQueue*);
std::atomic<GameQueueFn> g_game_queue_fn{nullptr};
bool launch_in_process(const std::wstring& dir) {
    char value[8] = {};
    size_t size = sizeof(value);
    bool game_intake = false;
    if (reshade::get_config_value(nullptr, "FrameWarp", "IntakeInGame", value, &size) && value[0] == '1') game_intake = true;
    size = sizeof(value);
    // (development, the hybrid's gate - ShadowIntake=1: the presenter's intake alone inside the game beside the exe, which
    // starts as usual - see App::shadow in the presenter)
    bool shadow = false;
    if (reshade::get_config_value(nullptr, "FrameWarp", "ShadowIntake", value, &size) && value[0] == '1') shadow = true;
    size = sizeof(value);
    if (!shadow && !game_intake && (!reshade::get_config_value(nullptr, "FrameWarp", "InProcessPresenter", value, &size) || value[0] != '1')) return false;
    ID3D12Device* device = g_producer ? g_producer->game_d3d12_device() : nullptr;
    if (!device || g_in_process_used.exchange(true)) return false;
    // (RivaTuner's overlay hooks every present in the game's process, ours too, and broke on the presenter's first one -
    // Armored Core VI at its title screen, 2026-10-27: the exe while it is there)
    // (not for the intake in the game: it never presents)
    if (!game_intake && GetModuleHandleW(L"RTSSHooks64.dll")) {
        g_producer->log_line("FrameWarp: RivaTuner's overlay is hooked into the game - FrameWarpPresenter.exe instead of the presenter inside the game");
        return false;
    }
    HMODULE dll = LoadLibraryW((dir + L"\\FrameWarpPresenter.dll").c_str());
    using RunFn = int (*)(DWORD, ID3D12Device*, const wchar_t*);
    auto run = dll ? reinterpret_cast<RunFn>(GetProcAddress(dll, "fw_presenter_run")) : nullptr;
    if (!run) {
        g_producer->log_line("FrameWarp: FrameWarpPresenter.dll not found next to the presenter - FrameWarpPresenter.exe instead");
        return false;
    }
    device->AddRef();
    if (game_intake && !shadow) {
        g_game_queue_fn = reinterpret_cast<GameQueueFn>(GetProcAddress(dll, "fw_presenter_game_queue"));
        if (!g_game_queue_fn.load()) { device->Release(); g_producer->log_line("FrameWarp: the intake in the game needs a newer FrameWarpPresenter.dll"); return false; }
        SetEnvironmentVariableW(L"FW_GAME_INTAKE", L"1");
        {  // (development, IntakeAtPresent=1: the intake's work sent at the game's present - see Renderer::set_intake_at_present)
            char at[8] = {};
            size_t at_size = sizeof(at);
            const bool at_present = reshade::get_config_value(nullptr, "FrameWarp", "IntakeAtPresent", at, &at_size) && at[0] == '1';
            SetEnvironmentVariableW(L"FW_INTAKE_AT_PRESENT", at_present ? L"1" : nullptr);
        }
        g_producer->log_line("FrameWarp: the intake in the game (IntakeInGame=1): FrameWarpPresenter.dll takes the frames in on the game's queue, the exe warps");
        std::thread([run, device, dir]() {
            run(GetCurrentProcessId(), device, dir.c_str());
            device->Release();
            g_game_queue_fn = nullptr;
        }).detach();
        return false;  // (the exe as usual - it warps only while the DLL hands sets over)
    }
    if (shadow) {
        SetEnvironmentVariableW(L"FW_SHADOW_INTAKE", L"1");
        std::thread([run, device, dir]() { run(GetCurrentProcessId(), device, dir.c_str()); device->Release(); }).detach();
        return false;  // (the exe as usual)
    }
    g_in_process_running = true;
    std::thread([run, device, dir]() {
        const int result = run(GetCurrentProcessId(), device, dir.c_str());
        device->Release();
        if (result != 0) g_producer->log_line("FrameWarp: the presenter did not start inside the game - FrameWarpPresenter.exe instead");
        g_presenter_launched = false;  // (the exe on the next frame, if reprojection is still on)
        g_in_process_running = false;
    }).detach();
    return true;
}

// The game's environment for the presenter without Steam's variables (Steam*, the Vulkan overlay layer's switch): the Steam
// overlay follows a game's child processes and, taking the presenter for the game, hooked its Present - and blocked there
// for good, AC6 twice on 2026-11-11 (see the presenter's give_up). Its log says whether the overlay is still in it.
std::vector<wchar_t> presenter_environment() {
    std::vector<wchar_t> out;
    wchar_t* const block = GetEnvironmentStringsW();
    if (!block) return out;
    for (const wchar_t* e = block; *e; e += wcslen(e) + 1) {
        if (_wcsnicmp(e, L"Steam", 5) == 0 || _wcsnicmp(e, L"ENABLE_VK_LAYER_VALVE", 21) == 0) continue;
        out.insert(out.end(), e, e + wcslen(e) + 1);
    }
    FreeEnvironmentStringsW(block);
    out.push_back(0);
    if (out.size() == 1) out.push_back(0);  // (an empty block: two zeros)
    return out;
}

// (the game runs elevated: a presenter Explorer starts - not elevated - could not open the game's shared memory or process)
bool game_elevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION e{};
    DWORD n = 0;
    const bool ok = GetTokenInformation(token, TokenElevation, &e, sizeof(e), &n) != 0;
    CloseHandle(token);
    return ok && e.TokenIsElevated;
}
// The presenter started by Explorer - the desktop's shell view, IShellDispatch2::ShellExecute - not by the game: no child of
// the game's, so the Steam overlay, which follows the game's child processes, is not injected into it. (Without Steam's
// variables it still was - AC6 2026-11-11 - and twice it blocked the presenter's Present for good: see the presenter's
// give_up.) Asked on a thread of its own and not waited for: a call into Explorer has no time limit, and a hung Explorer
// must not hold the game's present. The thread keeps the add-on loaded until it ends (FreeLibraryAndExitThread).
// g_explorer_state: 0 asked, 1 Explorer took it, 2 it did not.
std::atomic<int> g_explorer_state{0};
struct ExplorerLaunch { std::wstring path, args, dir; HMODULE module; };
DWORD WINAPI explorer_launch_thread(void* p) {
    std::unique_ptr<ExplorerLaunch> job(static_cast<ExplorerLaunch*>(p));
    bool done = false;
    if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
        {
            using Microsoft::WRL::ComPtr;
            ComPtr<IShellWindows> windows;
            ComPtr<IDispatch> desktop, background, application;
            ComPtr<IServiceProvider> provider;
            ComPtr<IShellBrowser> browser;
            ComPtr<IShellView> view;
            ComPtr<IShellFolderViewDual> folder_view;
            ComPtr<IShellDispatch2> shell;
            VARIANT location{}, empty{};
            location.vt = VT_I4; location.lVal = CSIDL_DESKTOP;
            long hwnd = 0;
            if (SUCCEEDED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&windows))) &&
                windows->FindWindowSW(&location, &empty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, &desktop) == S_OK && desktop &&
                SUCCEEDED(desktop.As(&provider)) && SUCCEEDED(provider->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) &&
                SUCCEEDED(browser->QueryActiveShellView(&view)) && SUCCEEDED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&background))) &&
                SUCCEEDED(background.As(&folder_view)) && SUCCEEDED(folder_view->get_Application(&application)) && application &&
                SUCCEEDED(application.As(&shell))) {
                BSTR file = SysAllocString(job->path.c_str());
                VARIANT a{}, d{}, op{}, show{};
                a.vt = VT_BSTR; a.bstrVal = SysAllocString(job->args.c_str());
                d.vt = VT_BSTR; d.bstrVal = SysAllocString(job->dir.c_str());
                op.vt = VT_BSTR; op.bstrVal = SysAllocString(L"open");
                show.vt = VT_I4; show.lVal = SW_SHOWNOACTIVATE;  // (never the game's focus)
                done = SUCCEEDED(shell->ShellExecute(file, a, d, op, show));
                SysFreeString(file); VariantClear(&a); VariantClear(&d); VariantClear(&op);
            }
        }
        CoUninitialize();
    }
    g_explorer_state = done ? 1 : 2;
    const HMODULE module = job->module;
    job.reset();
    if (module) FreeLibraryAndExitThread(module, 0);
    return 0;
}
// (true: asked - see g_explorer_state for what came of it)
bool launch_through_explorer(const std::wstring& path, const std::wstring& args, const std::wstring& dir) {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&explorer_launch_thread), &module);
    auto* job = new ExplorerLaunch{path, args, dir, module};
    g_explorer_state = 0;
    const HANDLE thread = CreateThread(nullptr, 0, explorer_launch_thread, job, 0, nullptr);
    if (!thread) { delete job; if (module) FreeLibrary(module); return false; }
    CloseHandle(thread);
    return true;
}
// (started through Explorer, when: Explorer refused it, or not registered in the shared memory 10 s later - it is started
// the usual way instead)
std::uint64_t g_explorer_tick = 0;
bool g_explorer_failed = false;

void launch_presenter() {
    if (g_presenter_launched) {
        if (!g_explorer_tick) return;
        const bool refused = g_explorer_state == 2;
        if (!refused && GetTickCount64() - g_explorer_tick < 10000) return;
        g_explorer_tick = 0;
        g_explorer_failed = true;
        if (g_producer) g_producer->log_line(refused ? "FrameWarp: Explorer did not start the presenter - started by the game instead"
                                                     : "FrameWarp: the presenter started through Explorer did not come up - started by the game instead");
    }
    g_presenter_launched = true;
    // Next to the add-on first. Some games (e.g. RE9's launcher) copy the DLLs from the game folder into a
    // staging folder and load them from there without subfolders, so also look next to the game's exe.
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring exe_dir = exe;
    exe_dir = exe_dir.substr(0, exe_dir.find_last_of(L"\\/"));
    const std::wstring candidates[] = {g_presenter_path, exe_dir + L"\\FrameWarp\\FrameWarpPresenter.exe"};
    const std::wstring args = L" --pid " + std::to_wstring(GetCurrentProcessId());
    // (development, [FrameWarp] keys in ReShade.ini, for an A/B in a game - handed to the presenter in its environment; see
    // dev_keys.hpp, and the presenter's log lines for what each does)
    for (const fw::DevKey& key : fw::kDevKeys) {
        char value[8] = {};
        size_t size = sizeof(value);
        const char c = reshade::get_config_value(nullptr, "FrameWarp", key.ini, value, &size) ? fw::dev_key_value(key, value[0]) : 0;
        const wchar_t text[2] = {static_cast<wchar_t>(c), 0};
        SetEnvironmentVariableW(key.wenv, c ? text : nullptr);
    }
    // (detailed diagnostics on at launch: the presenter's log from its first line - see its set_diagnostics)
    SetEnvironmentVariableW(L"FW_DIAG", g_producer && g_producer->shared() && g_producer->shared()->settings.record_diagnostics ? L"1" : nullptr);
    // (the same switches on the command line for a presenter Explorer starts - its environment is Explorer's)
    std::wstring env_args;
    for (const fw::DevKey& key : fw::kDevKeys) {
        wchar_t v[2] = {};
        if (GetEnvironmentVariableW(key.wenv, v, 2) == 1) env_args += L" --env " + std::wstring(key.wenv) + L"=" + v;
    }
    if (g_producer && g_producer->shared() && g_producer->shared()->settings.record_diagnostics) env_args += L" --env FW_DIAG=1";
    {  // (development, FW_DEV_OFF=<bits>: the Feature test's categories off from the start - the presenter's apply_feature_test)
        wchar_t v[16] = {};
        const DWORD n = GetEnvironmentVariableW(L"FW_DEV_OFF", v, 16);
        if (n > 0 && n < 16) env_args += L" --env FW_DEV_OFF=" + std::wstring(v);
    }
    fw::register_stencil_dump_events();  // (StencilDump/StencilMask: hooked only when one is on - see reshade_feed.cpp)
    DWORD error = ERROR_FILE_NOT_FOUND;
    for (const auto& path : candidates) {
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        std::wstring cmd = L"\"" + path + L"\"" + args;
        const std::wstring dir = path.substr(0, path.find_last_of(L"\\/"));
        if (launch_in_process(dir)) return;
        fw::output_effects::prepare(g_producer ? g_producer->shared() : nullptr, dir);  // (ReShade for the presenter's own picture)
        if (!g_explorer_failed && !game_elevated() && launch_through_explorer(path, args + env_args, dir)) {
            g_explorer_tick = GetTickCount64();
            return;
        }
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> env = presenter_environment();
        if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                           env.empty() ? nullptr : env.data(), dir.c_str(), &si, &pi)) {
            CloseHandle(pi.hThread);
            g_presenter_process = pi.hProcess;
            return;
        }
        error = GetLastError();
    }
    char text[512];
    std::snprintf(text, sizeof(text), "Failed to start the presenter (Windows error %lu). Looked in: %ls ; %ls", error,
                  candidates[0].c_str(), candidates[1].c_str());
    g_producer->set_message(text);
}

bool presenter_running() {
    if (g_in_process_running) return true;
    if (g_presenter_process && WaitForSingleObject(g_presenter_process, 0) == WAIT_TIMEOUT) return true;
    // Started some other way (e.g. by hand): adopt the presenter that registered in shared memory.
    const LONG pid = g_producer && g_producer->shared() ? g_producer->shared()->presenter.pid : 0;
    if (!pid) return false;
    if (HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid))) {
        if (WaitForSingleObject(h, 0) == WAIT_TIMEOUT) {
            if (g_presenter_process) CloseHandle(g_presenter_process);
            g_presenter_process = h;
            g_explorer_tick = 0;  // (came up - see launch_presenter)
            return true;
        }
        CloseHandle(h);
    }
    return false;
}

// More settings remembered per game (ReShade.ini, [FrameWarp]), as they are set in the panel: written when they
// change, read when the game starts, back to the defaults after an update (as the options above). Not
// remembered: Enable reprojection and the comparison/debug switches (Show original, Debug strip, Invert warp,
// Show the mask) - those never stick.
// keep: also kept over an update (how big the panel and the counter are drawn - a reader who needs them bigger needs them so
// after every update too).
struct Persisted { const char* key; std::uint32_t fw::Settings::*u; float fw::Settings::*f; bool keep = false; };
constexpr Persisted kPersisted[] = {
    {"UseMouse", &fw::Settings::use_mouse, nullptr},
    {"RotationExtrapolation", nullptr, &fw::Settings::rotation_extrapolation},
    {"AutoLatency", &fw::Settings::auto_prediction, nullptr},
    {"LatencySmoothness", nullptr, &fw::Settings::prediction_ms},
    {"FloorRelease", &fw::Settings::floor_release, nullptr},
    {"HoldReticles", &fw::Settings::hold_reticles, nullptr},
    {"GameHudLayers", &fw::Settings::game_hud_layers, nullptr},
    {"HudLearn", &fw::Settings::hud_learn, nullptr},
    {"FollowShare", &fw::Settings::follow_share, nullptr},
    {"ShareFromInput", &fw::Settings::share_from_input, nullptr},
    {"ForwardSplatWarp", &fw::Settings::warp_splat, nullptr},
    {"HoldWholeCharacter", &fw::Settings::hold_characters, nullptr},
    {"MaxExtrapolation", nullptr, &fw::Settings::max_horizon_ms},
    {"PresentLead", nullptr, &fw::Settings::present_lead_ms},
    {"PresentLeadAuto", &fw::Settings::present_lead_auto, nullptr},
    {"FrameCap", &fw::Settings::frame_cap, nullptr},
    {"EdgeFill", &fw::Settings::edge_fill, nullptr},
    {"MemoryResolution", &fw::Settings::memory_resolution, nullptr},
    {"FpsCounter", &fw::Settings::fps_counter, nullptr},
    {"FpsCounterScale", &fw::Settings::fps_counter_scale, nullptr, true},
    {"LatencyCounter", &fw::Settings::latency_counter, nullptr},
    {"UiScale", nullptr, &fw::Settings::ui_scale, true},
    {"ReShadeOnOutput", &fw::Settings::reshade_on_output, nullptr},
    {"ObjectInterpolation", &fw::Settings::object_interp, nullptr},
    {"EvenPacing", &fw::Settings::even_pacing, nullptr},
    {"WholePixels", &fw::Settings::whole_pixels, nullptr},
    {"EdgeLimit", nullptr, &fw::Settings::edge_limit_pct},
    {"EdgeUnlimited", &fw::Settings::edge_unlimited, nullptr},
    {"WarpEngine", &fw::Settings::warp_engine, nullptr},
    {"KeepHudStill", &fw::Settings::use_ui_tags, nullptr},
    {"KeepStillHud", &fw::Settings::no_warp_mask, nullptr},
    {"KeepStillCharacter", &fw::Settings::keep_attached, nullptr},
    {"ManualMouseGain", &fw::Settings::manual_gain, nullptr},
    {"ManualGainYaw", nullptr, &fw::Settings::manual_gain_x},
    {"ManualGainPitch", nullptr, &fw::Settings::manual_gain_y},
    {"ManualInputDelay", nullptr, &fw::Settings::manual_delay_ms},
};
constexpr std::size_t kPersistedCount = sizeof(kPersisted) / sizeof(kPersisted[0]);
double g_persisted[kPersistedCount];  // the values as last written or read

double persisted_value(const fw::Settings& s, const Persisted& p) { return p.u ? double(s.*(p.u)) : double(s.*(p.f)); }
void write_persisted(const Persisted& p, double v) {
    char text[32];
    if (p.u) std::snprintf(text, sizeof(text), "%u", static_cast<unsigned>(v));
    else std::snprintf(text, sizeof(text), "%.9g", v);
    reshade::set_config_value(nullptr, "FrameWarp", p.key, static_cast<const char*>(text));
}
// The settings with keys of their own in ReShade.ini (read where the add-on starts, written by the panel), and their
// defaults. GameCameraCheck is no setting: what the presenter found out about the game's own camera.
struct Saved { const char* key; int default_value; };
constexpr Saved kSaved[] = {{"HudFromDlssOutput", 2}, {"FillBehindHud", 1}, {"HoldOrbitedCharacter", 1},
                            {"NearCameraRule", 1}, {"RecordDiagnostics", 0}, {"BackgroundMemory", 1},
                            {"StretchWidth", 1}, {"GameCameraCheck", 0},
                            {"GpuPriority", 0}, {"ForceBorderless", 0}, {"Controller", 1}};
// At start: the remembered values (none yet, or after an update: the defaults are written instead).
void load_persisted(fw::Settings& s, bool reset) {
    for (std::size_t i = 0; i < kPersistedCount; ++i) {
        const Persisted& p = kPersisted[i];
        char text[32] = "";
        size_t size = sizeof(text);
        if ((!reset || p.keep) && reshade::get_config_value(nullptr, "FrameWarp", p.key, text, &size) && text[0]) {
            char* end = nullptr;
            const double v = std::strtod(text, &end);
            if (end != text && std::isfinite(v)) {
                if (p.u) s.*(p.u) = static_cast<std::uint32_t>(std::max(0.0, v));
                else s.*(p.f) = static_cast<float>(v);
            }
        } else if (reset) {
            write_persisted(p, persisted_value(s, p));
        }
        g_persisted[i] = persisted_value(s, p);
    }
}
// The panel's "Reset all settings to defaults": every setting, the remembered ones in ReShade.ini too (written on
// the next panel frame, as any change). Enable reprojection, the learned camera model and what was found out about
// the game stay.
void reset_all_settings(fw::Settings& s) {
    fw::Settings d;
    fw::default_settings(d);
    d.enabled = s.enabled;
    d.reset_calibration = s.reset_calibration;
    s = d;
    for (const auto& k : kSaved) {
        if (std::strcmp(k.key, "GameCameraCheck") == 0) continue;
        char value[8];
        std::snprintf(value, sizeof(value), "%d", k.default_value);
        reshade::set_config_value(nullptr, "FrameWarp", k.key, static_cast<const char*>(value));
    }
    fw::diag_log(reshade::log::level::info, "XPAR: all settings reset to the defaults (panel)");
}
// Every panel frame: what changed since the last write is written.
void save_persisted(const fw::Settings& s) {
    for (std::size_t i = 0; i < kPersistedCount; ++i) {
        const double v = persisted_value(s, kPersisted[i]);
        if (v != g_persisted[i]) { write_persisted(kPersisted[i], v); g_persisted[i] = v; }
    }
}

// Games that only run in exclusive fullscreen (option, saved per game, read when the game sets up its picture):
// nothing can be shown over exclusive fullscreen, so the game's swap chain stays windowed - at the game's
// resolution its window covers the screen like a borderless one - and its requests to go fullscreen are refused.
//
// Some games check that they got exclusive fullscreen and rebuild their swap chain until they do (Metro Redux:
// every ~50 ms once it came back into focus). So the game is also told it is fullscreen: the swap chain's
// GetFullscreenState, GetDesc and GetFullscreenDesc answer "fullscreen" while the option is on. These are
// patched in the DXGI swap chain's function table (no ReShade event for them), shared by every swap chain of
// the process, and pass everything else through unchanged.
bool force_borderless() {
    int value = 0;
    reshade::get_config_value(nullptr, "FrameWarp", "ForceBorderless", value);
    return value != 0;
}

std::atomic<bool> g_report_fullscreen{false};  // a fullscreen request was refused: the game is told it got it
std::atomic<int> g_refusals{0};
using GetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL*, IDXGIOutput**);
using GetDescFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, DXGI_SWAP_CHAIN_DESC*);
using GetFullscreenDescFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, DXGI_SWAP_CHAIN_FULLSCREEN_DESC*);

// Patched function table slots and their originals, per table: a process can have swap chains of more than one
// implementation (a frame generation's own swap chain around the game's, Requiem), each with its own table - one
// "original" for all of them called the wrong implementation's function with the object (Requiem crashed as it set
// HDR10). Hooks look up the original of the table of the object they are called on. Entries are only added (a few),
// published by the count, read without a lock.
struct SlotPatch { void** table; int index; void* original; };
SlotPatch g_patches[64];
std::atomic<int> g_patch_count{0};
std::mutex g_patch_mutex;
void* original_of(void* object, int index) {
    void** const table = *reinterpret_cast<void***>(object);
    const int n = g_patch_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (g_patches[i].table == table && g_patches[i].index == index) return g_patches[i].original;
    return nullptr;
}

HRESULT STDMETHODCALLTYPE reported_fullscreen_state(IDXGISwapChain* sc, BOOL* fullscreen, IDXGIOutput** target) {
    const auto original = reinterpret_cast<GetFullscreenStateFn>(original_of(sc, 11));
    if (!original) return E_FAIL;
    const HRESULT hr = original(sc, fullscreen, target);
    if (SUCCEEDED(hr) && g_report_fullscreen) {
        if (fullscreen) *fullscreen = TRUE;
        if (target && !*target) sc->GetContainingOutput(target);
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE reported_desc(IDXGISwapChain* sc, DXGI_SWAP_CHAIN_DESC* desc) {
    const auto original = reinterpret_cast<GetDescFn>(original_of(sc, 12));
    if (!original) return E_FAIL;
    const HRESULT hr = original(sc, desc);
    if (SUCCEEDED(hr) && desc && g_report_fullscreen) desc->Windowed = FALSE;
    return hr;
}
HRESULT STDMETHODCALLTYPE reported_fullscreen_desc(IDXGISwapChain1* sc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* desc) {
    const auto original = reinterpret_cast<GetFullscreenDescFn>(original_of(sc, 19));
    if (!original) return E_FAIL;
    const HRESULT hr = original(sc, desc);
    if (SUCCEEDED(hr) && desc && g_report_fullscreen) desc->Windowed = FALSE;
    return hr;
}

template <typename Fn>
void patch_slot(void** table, int index, Fn hook) {
    std::lock_guard<std::mutex> lock(g_patch_mutex);
    if (table[index] == reinterpret_cast<void*>(hook)) return;
    const int n = g_patch_count.load();
    if (n >= 64) return;
    DWORD protect = 0;
    if (!VirtualProtect(&table[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &protect)) return;
    g_patches[n] = {table, index, table[index]};
    g_patch_count.store(n + 1, std::memory_order_release);  // (published before the hook can be reached)
    table[index] = reinterpret_cast<void*>(hook);
    VirtualProtect(&table[index], sizeof(void*), protect, &protect);
    FlushInstructionCache(GetCurrentProcess(), &table[index], sizeof(void*));
}

// Function table slots: IDXGISwapChain GetFullscreenState 11, GetDesc 12; IDXGISwapChain1 GetFullscreenDesc 19.
void report_fullscreen_for(swapchain* sc) {
    const auto api = sc->get_device()->get_api();
    if (!g_report_fullscreen || (api != device_api::d3d10 && api != device_api::d3d11 && api != device_api::d3d12)) return;
    auto* dxgi = reinterpret_cast<IDXGISwapChain*>(sc->get_native());
    if (!dxgi) return;
    void** table = *reinterpret_cast<void***>(dxgi);
    patch_slot(table, 11, &reported_fullscreen_state);
    patch_slot(table, 12, &reported_desc);
    IDXGISwapChain1* dxgi1 = nullptr;
    if (SUCCEEDED(dxgi->QueryInterface(IID_PPV_ARGS(&dxgi1))) && dxgi1) {
        patch_slot(*reinterpret_cast<void***>(dxgi1), 19, &reported_fullscreen_desc);
        dxgi1->Release();
    }
}

// The game's colour space (HDR): games set HDR10 or scRGB with SetColorSpace1 after creating their swap chain, and
// again when HDR is switched in their menus (Stalker 2: 12 after the swap chain, 0 / 12 from the menu), which
// init_swapchain does not see. DXGI keeps it where it can be read: its swap chains answer IDXGISwapChainTest, whose
// GetColorSpace1 returns it, and ReShade (like Special K) also stores it as private data on the swap chain each time
// the game sets it. Read at every present of the game's swap chain - no hook: patching SetColorSpace1 in the swap
// chain's function table looped with the Steam overlay's own hook of it until the stack ran out (Requiem, HDR).
MIDL_INTERFACE("8C803E30-9E41-4DDF-B206-46F28E90E405") IDXGISwapChainTest : IUnknown {
    virtual bool STDMETHODCALLTYPE HasProxyFrontBufferSurface() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetFrameStatisticsTest(void*) = 0;
    virtual void STDMETHODCALLTYPE EmulateXBOXBehavior(BOOL) = 0;
    virtual DXGI_COLOR_SPACE_TYPE STDMETHODCALLTYPE GetColorSpace1() = 0;
};
constexpr GUID kSwapChainColorSpaceData = {0x18b57e4, 0x1493, 0x4953, {0xad, 0xf2, 0xde, 0x6d, 0x99, 0xcc, 0x5, 0xe5}};
bool read_color_space(swapchain* sc, std::uint32_t& color_space) {
    const auto api = sc->get_device()->get_api();
    if (api != device_api::d3d10 && api != device_api::d3d11 && api != device_api::d3d12) return false;
    auto* dxgi = reinterpret_cast<IDXGISwapChain*>(sc->get_native());
    if (!dxgi) return false;
    IDXGISwapChainTest* test = nullptr;
    if (SUCCEEDED(dxgi->QueryInterface(__uuidof(IDXGISwapChainTest), reinterpret_cast<void**>(&test))) && test) {
        color_space = static_cast<std::uint32_t>(test->GetColorSpace1());
        test->Release();
        return true;
    }
    DXGI_COLOR_SPACE_TYPE cs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    UINT size = sizeof(cs);
    if (FAILED(dxgi->GetPrivateData(kSwapChainColorSpaceData, &size, &cs)) || size != sizeof(cs)) return false;
    color_space = static_cast<std::uint32_t>(cs);
    return true;
}

void log_refusal() {
    // (once, then every 100th: a game asking again and again is worth seeing, not a log full of it)
    const int n = ++g_refusals;
    if (n == 1 || n % 100 == 0) {
        char text[160];
        std::snprintf(text, sizeof(text), "XPAR: exclusive fullscreen refused (%d so far): the game stays in a window and is told it is fullscreen", n);
        fw::diag_log(reshade::log::level::info, text);
    }
}
bool on_create_swapchain(reshade::api::device_api, reshade::api::swapchain_desc& desc, void*) {
    if (!desc.fullscreen_state || !force_borderless()) return false;
    desc.fullscreen_state = false;
    g_report_fullscreen = true;
    log_refusal();
    return true;
}
bool on_set_fullscreen_state(reshade::api::swapchain*, bool fullscreen, void*) {
    if (!fullscreen || !force_borderless()) return false;
    g_report_fullscreen = true;
    log_refusal();
    return true;
}

// This build of the add-on: the version and its own link time stamp (PE header) - the settings saved per game belong to
// it (on_init_swapchain), so does the saved HUD point (hud_learn::set_profile).
const char* addon_build() {
    static char build[48] = "";
    if (!build[0]) {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&load_persisted), &self);
        unsigned stamp = 0;
        if (self) {
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(self);
            stamp = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const char*>(self) + dos->e_lfanew)->FileHeader.TimeDateStamp;
        }
        std::snprintf(build, sizeof(build), "%s+%08x", FW_VERSION, stamp);
    }
    return build;
}

// The swap chain the producer follows, and one made after it that takes over only once it presents. Helpers make
// swap chains of their own that never present - Epic Online Services' overlay a 2x2 one on a device of its own, right
// after EDF6's - and taking those at creation left the presenter on a 2x2 picture that never came (and the game's
// device let go of when the helper's went away). A swap chain the game replaces its own with presents at once.
std::atomic<swapchain*> g_attached_chain{nullptr};
std::atomic<swapchain*> g_waiting_chain{nullptr};
std::atomic<device*> g_attached_d3d11{nullptr};  // (the D3D11 device the producer opened its textures on)

void attach_swapchain(swapchain* sc) {
    device* dev = sc->get_device();
    if (!g_producer) return;
    if (dev->get_api() == device_api::d3d12) {
        if (!g_producer->attach(reinterpret_cast<ID3D12Device*>(dev->get_native()))) return;
    } else if (dev->get_api() == device_api::vulkan) {
        if (!g_producer->attach_vulkan(dev)) return;
    } else if (dev->get_api() == device_api::d3d11) {
        if (!g_producer->attach_d3d11(dev)) return;
        g_attached_d3d11 = dev;
    } else {
        return;
    }
    g_attached_chain = sc;
    if (g_waiting_chain == sc) g_waiting_chain = nullptr;
    const auto desc = dev->get_resource_desc(sc->get_current_back_buffer());
    g_producer->set_swapchain(static_cast<HWND>(sc->get_hwnd()), desc.texture.width, desc.texture.height,
                              static_cast<DXGI_FORMAT>(desc.texture.format), to_dxgi_color_space(sc->get_color_space()));
    fw::install_ngx_hooks(g_producer.get());
    if (dev->get_api() == device_api::d3d12) {  // (Streamline and FSR: D3D12 only for now)
        fw::install_streamline_hooks(g_producer.get());
        fw::install_ffx_hooks(g_producer.get());
    }
    if (dev->get_api() == device_api::d3d12 || dev->get_api() == device_api::d3d11 || dev->get_api() == device_api::vulkan)
        fw::install_reshade_feed(g_producer.get());
    // The settings remembered per game (ReShade.ini, [FrameWarp]). They belong to the build that saved them:
    // after an update - any new build, a test build of the same version too - they go back to the defaults,
    // so the improved defaults apply right after installing it. The build: the version and the add-on's own
    // link time stamp (PE header).
    const char* const build = addon_build();
    char saved_version[48] = "";
    size_t size = sizeof(saved_version);
    bool settings_reset = false;
    if (!reshade::get_config_value(nullptr, "FrameWarp", "SettingsVersion", saved_version, &size) ||
        std::strcmp(saved_version, build) != 0) {
        settings_reset = true;
        for (const auto& k : kSaved) {
            // (Record detailed diagnostics stays as it was: a test round with a new build is when it is wanted)
            if (std::strcmp(k.key, "RecordDiagnostics") == 0) continue;
            char value[8];
            std::snprintf(value, sizeof(value), "%d", k.default_value);
            reshade::set_config_value(nullptr, "FrameWarp", k.key, static_cast<const char*>(value));
        }
        reshade::set_config_value(nullptr, "FrameWarp", "SettingsVersion", static_cast<const char*>(build));
        if (saved_version[0]) {
            char text[160];
            std::snprintf(text, sizeof(text), "XPAR updated from %s to %s: settings reset to the defaults", saved_version, build);
            fw::diag_log(reshade::log::level::info, text);
        }
    }
    auto saved = [&](const char* key) {
        int value = 0;
        for (const auto& k : kSaved) if (std::strcmp(k.key, key) == 0) value = k.default_value;
        reshade::get_config_value(nullptr, "FrameWarp", key, value);
        return value;
    };
    if (auto* shared = g_producer->shared()) {
        const int from_scene = saved("HudFromDlssOutput");
        shared->settings.hud_from_scene = from_scene == 2 ? 2 : (from_scene != 0 ? 1 : 0);
        shared->settings.hud_fill = saved("FillBehindHud") != 0;
        shared->settings.turn_rule = saved("HoldOrbitedCharacter") != 0;
        shared->settings.near_camera_rule = saved("NearCameraRule") != 0;
        // ([FrameWarp] DiagnosticsOn=1, development: detailed diagnostics on in every run - the test games; never in a shipped ini)
        char dev_diag[4] = {};
        size_t dev_diag_size = sizeof(dev_diag);
        const bool diag_forced = reshade::get_config_value(nullptr, "FrameWarp", "DiagnosticsOn", dev_diag, &dev_diag_size) && dev_diag[0] == '1';
        shared->settings.record_diagnostics = saved("RecordDiagnostics") != 0 || diag_forced;
        fw::g_diag = shared->settings.record_diagnostics != 0;  // (see diag.hpp)
        shared->settings.background_memory = saved("BackgroundMemory") != 0;
        shared->settings.stretch_width = static_cast<std::uint32_t>(std::clamp(saved("StretchWidth"), 0, 32));
        shared->settings.gpu_priority = static_cast<std::uint32_t>(std::clamp(saved("GpuPriority"), 0, 2));
        shared->settings.use_controller = saved("Controller") != 0;
        load_persisted(shared->settings, settings_reset);
        // What the presenter found out about the game's own camera in an earlier run (Shared::game_camera_check).
        InterlockedExchange(&shared->game_camera_check, std::clamp(saved("GameCameraCheck"), 0, 2));
    }
}

void on_init_swapchain(swapchain* sc, bool) {
    report_fullscreen_for(sc);
    swapchain* const attached = g_attached_chain;
    if (attached && attached != sc) {
        // (another swap chain is followed: this one takes over at its first present - see g_waiting_chain)
        g_waiting_chain = sc;
        const auto desc = sc->get_device()->get_resource_desc(sc->get_current_back_buffer());
        char text[128];
        std::snprintf(text, sizeof(text), "XPAR: another swap chain (%ux%u): followed once it presents", desc.texture.width, desc.texture.height);
        fw::diag_log(reshade::log::level::info, text);
        return;
    }
    attach_swapchain(sc);
}

void on_destroy_swapchain(swapchain* sc, bool resize) {
    if (resize) return;
    swapchain* expected = sc;
    g_attached_chain.compare_exchange_strong(expected, nullptr);
    expected = sc;
    g_waiting_chain.compare_exchange_strong(expected, nullptr);
}

// The panel starts as a tab in ReShade's bar, next to Home. ReShade opens an add-on's panel as a loose window and
// writes where the windows are only when one of its own settings changes or the game takes its device down in an
// orderly way - Dark Souls Remastered never does, so a panel docked by hand was loose again on every launch. So
// before ReShade reads its window layout: the panel's saved entry gets Home's dock node, unless it has one of its
// own; where the user pulled the panel out of the bar ([FrameWarp] PanelDocked=0, see draw_overlay) it loses it.
// The layout is the list ReShade keeps under [OVERLAY] Window: "[Window][name]" followed by that window's lines.
void dock_panel_by_default() {
    char choice[8] = "";
    size_t choice_size = sizeof(choice);
    const bool loose = reshade::get_config_value(nullptr, "FrameWarp", "PanelDocked", choice, &choice_size) && choice[0] == '0';
    std::vector<std::string> lines;
    size_t size = 0;
    if (reshade::get_config_value(nullptr, "OVERLAY", "Window", nullptr, &size) && size > 1) {
        std::string raw(size, '\0');
        size_t got = size;
        reshade::get_config_value(nullptr, "OVERLAY", "Window", raw.data(), &got);
        for (size_t at = 0; at < got;) {
            const size_t end = std::min(raw.find('\0', at), got);
            lines.emplace_back(raw, at, end - at);
            at = end + 1;
        }
    }
    const auto save = [&lines] {
        std::string raw;
        for (const std::string& line : lines) raw.append(line).push_back('\0');
        reshade::set_config_value(nullptr, "OVERLAY", "Window", raw.data(), raw.size());
    };
    if (loose) {
        // Pulled out of the bar: the saved entry may still say docked (written here, or by ReShade before the
        // panel was pulled out and never since) - without its dock node the panel comes up as a loose window.
        bool in_panel = false, changed = false;
        for (size_t i = 0; i < lines.size();) {
            if (!lines[i].empty() && lines[i][0] == '[') in_panel = lines[i] == "[Window][XPAR]";
            if (in_panel && lines[i].rfind("DockId=", 0) == 0) {
                lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(i));
                changed = true;
            } else {
                ++i;
            }
        }
        if (changed) save();
        return;
    }
    // (no layout saved yet: ReShade's first node, the one it docks its own tabs into, is 1)
    std::string dock = lines.empty() ? "DockId=0x00000001" : "";
    size_t panel_end = 0;  // one past the panel's last line; 0: no entry
    bool in_home = false, in_panel = false;
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string& line = lines[i];
        if (!line.empty() && line[0] == '[') {
            in_home = line == "[Window][###home]";
            in_panel = line == "[Window][XPAR]";
        } else if (line.rfind("DockId=", 0) == 0) {
            if (in_panel) return;  // docked where the user put it
            if (in_home) dock = line.substr(0, line.find(','));  // (without Home's place in the tab order)
        }
        if (in_panel) panel_end = i + 1;
    }
    if (dock.empty()) return;  // Home itself is a loose window: no bar to go into
    if (panel_end) {
        lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(panel_end), dock);
    } else {
        lines.insert(lines.end(), {"[Window][XPAR]", "Collapsed=0", dock});
    }
    save();
}

// The ReShade menu takes the mouse and is drawn on the final frame only (not in a game's HUD layers): while
// it is open the presenter shows the game's frame as it is and ignores the mouse.
bool on_open_overlay(effect_runtime*, bool open, reshade::api::input_source) {
    if (g_producer && g_producer->shared()) InterlockedExchange(&g_producer->shared()->overlay_open, open ? 1 : 0);
    return false;  // never block the menu
}

// Vulkan games: what the add-on copies must allow copies (transfer source). Games rarely give that to depth
// buffers and motion vectors, which they only sample; add it where DLSS takes its inputs from.
bool on_create_resource(device* dev, resource_desc& desc, subresource_data*, resource_usage) {
    if (dev->get_api() != device_api::vulkan || desc.type != resource_type::texture_2d || desc.texture.samples != 1) return false;
    if ((desc.usage & resource_usage::copy_source) != 0) return false;
    const bool depth = (desc.usage & resource_usage::depth_stencil) != 0;
    const bool two_channel = desc.texture.format == format::r16g16_float || desc.texture.format == format::r32g32_float;
    const bool storage = (desc.usage & resource_usage::unordered_access) != 0;  // upscaler outputs
    if (!depth && !two_channel && !storage && !fw::mv_probe::wants_copyable(desc.texture.format, desc.usage)) return false;
    desc.usage |= resource_usage::copy_source;
    return true;
}

// Vulkan: the frame copied at reshade_present, signalled at finish_present (see present_vulkan).
struct PendingVk { command_queue* queue = nullptr; std::uint64_t token = 0; };
PendingVk g_pending_vk;
bool g_finish_present_seen = false;

// Vulkan: the images imported into the game's device go before the device does.
void on_destroy_device(device* dev) {
    if (g_producer && dev->get_api() == device_api::vulkan) {
        g_pending_vk = {};
        g_producer->detach_vulkan();
    }
    // (only the device the producer opened its textures on: a helper's device going away leaves the game's alone)
    device* expected = dev;
    if (g_producer && dev->get_api() == device_api::d3d11 && g_attached_d3d11.compare_exchange_strong(expected, nullptr)) g_producer->detach_d3d11();
}

// Vulkan games: the copy goes into the ReShade queue's immediate command buffer, which ReShade submits
// right before the present, waiting for the game's rendering (the present's wait semaphores). Flushing
// it here instead would submit the copy (and ReShade's own drawing) without that wait: the copy could
// read a backbuffer still being rendered (torn frames). So the timeline signal that tells the presenter
// the frame is complete follows in finish_present, after ReShade's submission. (Until finish_present is
// seen, e.g. an older ReShade without it, the copy is flushed here as before.)

void present_vulkan(effect_runtime* runtime, command_queue* queue) {
    fw::install_ngx_hooks(g_producer.get());
    const resource bb = runtime->get_current_back_buffer();
    const auto desc = queue->get_device()->get_resource_desc(bb);
    command_list* cl = queue->get_immediate_command_list();
    const auto token = g_producer->begin_present_vk(bb.handle, static_cast<DXGI_FORMAT>(desc.texture.format), desc.texture.width,
                                                    desc.texture.height, reinterpret_cast<void*>(cl->get_native()));
    if (g_finish_present_seen) {
        // (a present that failed has no finish_present: its copy was submitted with it all the same)
        if (g_pending_vk.token) g_producer->finish_present_vk(g_pending_vk.queue, g_pending_vk.token);
        g_pending_vk = {queue, token};
    } else {
        queue->flush_immediate_command_list();
        g_producer->finish_present_vk(queue, token);
    }
    if (token && g_producer->shared()->settings.enabled && !presenter_running()) launch_presenter();
}

// Every present ReShade sees (frame generation diagnostics: which swapchains get which images).
// (the producer's own copy of a tag, recorded on the game's list: ReShade's name for that list, see tl_tag_list)
void on_tag_barrier(command_list* cmd, uint32_t, const resource*, const resource_usage*, const resource_usage*) {
    if (fw::tl_tagging && cmd) fw::tl_tag_list = cmd->get_native();
}
bool on_tag_copy_region(command_list* cmd, resource, uint32_t, const subresource_box*, resource, uint32_t, const subresource_box*, filter_mode) {
    if (fw::tl_tagging && cmd) fw::tl_tag_list = cmd->get_native();
    return false;
}
bool on_tag_copy(command_list* cmd, resource, resource) {
    if (fw::tl_tagging && cmd) fw::tl_tag_list = cmd->get_native();
    return false;
}
void on_execute_command_list(command_queue*, command_list* cmd) {
    if (g_producer && cmd) g_producer->on_execute(cmd->get_native());
}
// (development prototype, dev/PLAN_queue_load_prototype.md - [FrameWarp] QueueLoadMs=2.0, Direct3D 12 games: a dummy compute load
// on the game's own present queue at each present, calibrated by GPU time stamps to that many ms, toggled live with Ctrl+Shift+L.
// The question: does work on the game's own queue cost the game only its own GPU time - no switch between processes, nothing
// copied across? Test with reprojection off (the presenter paused). Never waits: a slot whose last use is not done is skipped.)
namespace queue_load {
using Microsoft::WRL::ComPtr;
constexpr int kSlots = 3;
constexpr char kShader[] = R"(
RWTexture2D<float4> t : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    float4 v = t[id.xy];
    [unroll] for (int i = 0; i < 16; ++i) v = frac(v * 1.6180339 + float4(0.1, 0.2, 0.3, 0.4) + sin(v.wxyz));
    t[id.xy] = v;
})";
struct State {
    bool checked = false, wanted = false, failed = false, on = false, key_was_down = false;
    double target_ms = 0;
    ID3D12CommandQueue* queue = nullptr;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> tex, readback;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12QueryHeap> stamps;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandAllocator> alloc[kSlots];
    ComPtr<ID3D12GraphicsCommandList> list;
    std::uint64_t slot_value[kSlots] = {}, fence_value = 0;
    bool slot_pending[kSlots] = {};
    int slot = 0, passes = 8, logged = 0, skipped = 0;
    double ms_sum = 0, freq = 1;
} g;
// (QueueLoadPasses=N: N passes every present, not calibrated - the same work whatever else cuts in on the GPU; the timestamps
// then include other processes' work, e.g. the presenter's warps)
int g_fixed_passes = 0;

bool setup(ID3D12CommandQueue* queue) {
    if (g.queue == queue) return !g.failed;
    g = State{true, g.wanted, false, g.on, g.key_was_down, g.target_ms};
    g.queue = queue;
    g.failed = true;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&g.device)))) return false;
    const D3D12_COMMAND_QUEUE_DESC qd = queue->GetDesc();
    if (qd.Type != D3D12_COMMAND_LIST_TYPE_DIRECT && qd.Type != D3D12_COMMAND_LIST_TYPE_COMPUTE) return false;
    UINT64 f = 0;
    if (FAILED(queue->GetTimestampFrequency(&f)) || !f) return false;
    g.freq = double(f);
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "queue_load", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors))) return false;
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable = {1, &range};
    D3D12_ROOT_SIGNATURE_DESC rsd{1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> rs;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs, &errors)) ||
        FAILED(g.device->CreateRootSignature(0, rs->GetBufferPointer(), rs->GetBufferSize(), IID_PPV_ARGS(&g.root)))) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g.root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.pso)))) return false;
    D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = 3840; td.Height = 2160; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(g.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&g.tex)))) return false;
    D3D12_HEAP_PROPERTIES rb{}; rb.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = kSlots * 16; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g.device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g.readback)))) return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.heap)))) return false;
    g.device->CreateUnorderedAccessView(g.tex.Get(), nullptr, nullptr, g.heap->GetCPUDescriptorHandleForHeapStart());
    D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kSlots * 2, 0};
    if (FAILED(g.device->CreateQueryHeap(&qh, IID_PPV_ARGS(&g.stamps)))) return false;
    if (FAILED(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)))) return false;
    for (auto& a : g.alloc) if (FAILED(g.device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&a)))) return false;
    if (FAILED(g.device->CreateCommandList(0, qd.Type, g.alloc[0].Get(), nullptr, IID_PPV_ARGS(&g.list)))) return false;
    g.list->Close();
    g.failed = false;
    reshade::log::message(reshade::log::level::info, "XPAR queue load (prototype): ready on the game's present queue");
    return true;
}

void on_present(command_queue* queue) {
    if (!g.checked) {
        g.checked = true;
        char value[32] = {};
        size_t size = sizeof(value);
        if (reshade::get_config_value(nullptr, "FrameWarp", "QueueLoadMs", value, &size)) g.target_ms = std::atof(value);
        size = sizeof(value);
        if (reshade::get_config_value(nullptr, "FrameWarp", "QueueLoadPasses", value, &size)) g_fixed_passes = std::clamp(std::atoi(value), 0, 400);
        g.wanted = g.target_ms > 0 || g_fixed_passes > 0;
        if (g.wanted) reshade::log::message(reshade::log::level::info, "XPAR queue load (prototype): key set - Ctrl+Shift+L turns it on and off");
    }
    if (!g.wanted || !queue || queue->get_device()->get_api() != device_api::d3d12) return;
    const bool down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000) && (GetAsyncKeyState('L') & 0x8000);
    if (down && !g.key_was_down) {
        g.on = !g.on;
        char text[96];
        std::snprintf(text, sizeof(text), "XPAR queue load (prototype): %s (target %.2f ms a present)", g.on ? "ON" : "OFF", g.target_ms);
        reshade::log::message(reshade::log::level::info, text);
    }
    g.key_was_down = down;
    if (!g.on) return;
    auto* q = reinterpret_cast<ID3D12CommandQueue*>(queue->get_native());
    if (!setup(q)) return;
    const int s = g.slot;
    if (g.slot_pending[s]) {
        if (g.fence->GetCompletedValue() < g.slot_value[s]) { ++g.skipped; return; }  // (never wait)
        std::uint64_t* t = nullptr;
        D3D12_RANGE r{SIZE_T(s) * 16, SIZE_T(s) * 16 + 16};
        if (SUCCEEDED(g.readback->Map(0, &r, reinterpret_cast<void**>(&t)))) {
            const std::uint64_t a = t[s * 2], b = t[s * 2 + 1];
            D3D12_RANGE none{0, 0};
            g.readback->Unmap(0, &none);
            if (b > a) {
                const double ms = double(b - a) * 1000.0 / g.freq;
                g.ms_sum += ms;
                // (passes follow the target: proportional, damped, 1..400)
                const double want = g.passes * g.target_ms / std::max(ms, 0.01);
                g.passes = g_fixed_passes ? g_fixed_passes : std::clamp(int(std::lround(0.7 * g.passes + 0.3 * want)), 1, 400);
                if (++g.logged >= 600) {
                    char text[160];
                    std::snprintf(text, sizeof(text), "XPAR queue load (prototype): target %.2f ms, measured %.2f ms a present on the game's queue, %d passes, %d presents skipped",
                                  g.target_ms, g.ms_sum / g.logged, g.passes, g.skipped);
                    reshade::log::message(reshade::log::level::info, text);
                    g.logged = 0; g.ms_sum = 0; g.skipped = 0;
                }
            }
        }
        g.slot_pending[s] = false;
    }
    g.alloc[s]->Reset();
    g.list->Reset(g.alloc[s].Get(), g.pso.Get());
    ID3D12DescriptorHeap* heaps[] = {g.heap.Get()};
    g.list->SetDescriptorHeaps(1, heaps);
    g.list->SetComputeRootSignature(g.root.Get());
    g.list->SetComputeRootDescriptorTable(0, g.heap->GetGPUDescriptorHandleForHeapStart());
    g.list->EndQuery(g.stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, s * 2);
    D3D12_RESOURCE_BARRIER uav{}; uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; uav.UAV.pResource = g.tex.Get();
    if (g_fixed_passes) g.passes = g_fixed_passes;
    for (int i = 0; i < g.passes; ++i) {
        g.list->Dispatch(3840 / 8, 2160 / 8, 1);
        g.list->ResourceBarrier(1, &uav);
    }
    g.list->EndQuery(g.stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, s * 2 + 1);
    g.list->ResolveQueryData(g.stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, s * 2, 2, g.readback.Get(), UINT64(s) * 16);
    if (FAILED(g.list->Close())) return;
    ID3D12CommandList* lists[] = {g.list.Get()};
    q->ExecuteCommandLists(1, lists);
    q->Signal(g.fence.Get(), ++g.fence_value);
    g.slot_value[s] = g.fence_value;
    g.slot_pending[s] = true;
    g.slot = (s + 1) % kSlots;
}
}  // namespace queue_load

void on_present(command_queue* queue, swapchain* chain, const rect*, const rect*, uint32_t, const rect*) {
    // (the intake in the game: the queue the game presents on, for FrameWarpPresenter.dll - see g_game_queue_fn)
    if (const GameQueueFn fn = g_game_queue_fn.load(); fn && queue && queue->get_device()->get_api() == device_api::d3d12)
        fn(reinterpret_cast<ID3D12CommandQueue*>(queue->get_native()));
    queue_load::on_present(queue);
    // (a swap chain made after the followed one presents: it is the game's now - see g_waiting_chain)
    if (chain && chain == g_waiting_chain.load()) {
        fw::diag_log(reshade::log::level::info, "XPAR: the newer swap chain presents: followed from now on");
        attach_swapchain(chain);
    }
    // (the game's colour space, see read_color_space: the presenter's output follows it)
    if (g_producer && g_producer->shared() && chain &&
        reinterpret_cast<std::uint64_t>(chain->get_hwnd()) == g_producer->shared()->game_hwnd) {
        // (diagnostics: the draws of one game frame, on Ctrl+Shift+D - see ui_probe.hpp)
        fw::ui_probe::on_present(chain, g_producer->shared()->settings.record_diagnostics != 0);
        fw::g_diag = g_producer->shared()->settings.record_diagnostics != 0;  // (the add-on's log lines - see diag.hpp)
        fw::ui_layer::on_present(chain);
        {
            const auto& sh = *g_producer->shared();
            // (paused too while the game's frame generation hands the frames over - generation_active, the presents' own test:
            // its comparison and the learned point's HUD go only with a present's frame, so nothing it does could reach the
            // presenter. Returnal with DLSS FG: candidates tried for nothing, copies taken every frame. A learned point is kept.)
            // (and while the ReShade menu is open: it is drawn on the picture the comparison reads, and taken for HUD - EDF6's saved
            // point dropped when the menu was opened and closed while turning)
            {   // (Relearn: also what was found of how the game draws its HUD - hud_learn drops its point itself)
                static std::uint32_t relearn_seen = 0;
                const std::uint32_t relearn = sh.settings.hud_relearn + sh.presenter.bench_relearn;
                if (relearn != relearn_seen) {
                    relearn_seen = relearn;
                    fw::ui_layer::forget();
                    g_producer->forget_hud();
                    fw::diag_log(reshade::log::level::info, "XPAR: Relearn - how the game draws its HUD forgotten, found again as on a fresh start");
                }
            }
            fw::hud_learn::on_present(chain, fw::hud_learn_on(sh.settings), g_producer->game_gives_hud() || g_producer->generation_active() || sh.overlay_open != 0,
                                      sh.presenter.hud_learn_pick,
                                      sh.presenter.hud_learn_fail, sh.settings.hud_relearn + sh.presenter.bench_relearn,
                                      sh.presents_without_frame < 3);  // (3: as the presenter's "has frames")
        }
        const auto learn = fw::hud_learn::status();
        g_producer->shared()->hooks.learn_candidates = learn.candidates;
        g_producer->shared()->hooks.learn_active = learn.active;
        g_producer->shared()->hooks.learn_locked = learn.locked;
        std::uint32_t cs = 0;
        if (read_color_space(chain, cs) && g_producer->shared()->color_space != cs) {
            g_producer->shared()->color_space = cs;
            char text[96];
            std::snprintf(text, sizeof(text), "XPAR: the game's colour space is now %u", cs);
            fw::diag_log(reshade::log::level::info, text);
        }
    }
    if (g_producer && g_producer->ready() && chain)
        fw::push_event(g_producer->shared(), fw::kEvSwapPresent, reinterpret_cast<std::uintptr_t>(chain), chain->get_current_back_buffer_index());
}

// (a frame ReShade presented with its effects - set by on_reshade_present, taken by the frame cap in on_finish_present: Metro 2033
// Redux presents 121-130 times a second on its own window against 47-50 frames, the rest presents that show nothing new to
// ReShade; the cap took them all for frames)
std::atomic<bool> g_frame_presented{false};

void on_finish_present(command_queue* queue, swapchain* chain) {
    const bool game_chain = chain && (!g_producer || !g_producer->shared() || !g_producer->shared()->game_hwnd ||
                                      reinterpret_cast<std::uint64_t>(chain->get_hwnd()) == g_producer->shared()->game_hwnd);
    if (game_chain) fw::present_ceiling(chain->get_hwnd());
    // (the cap too only on the game's own window: Metro 2033 Redux presents another swap chain through the same device, 121-130
    // presents a second against its 47-50 frames - the cap took them all for frames, and its one frame queued for half a frame)
    const bool frame_presented = g_frame_presented.exchange(false, std::memory_order_acq_rel);
    if (queue && game_chain && frame_presented && g_producer && g_producer->shared()) {
        auto* sh = g_producer->shared();
        fw::frame_cap_after_present(queue, sh->settings.frame_cap != 0 && sh->settings.enabled != 0, g_producer->generation_active());
        const fw::FrameCapStatus cap = fw::frame_cap_status();
        sh->hooks.cap_active = cap.active; sh->hooks.cap_reflex = cap.reflex; sh->hooks.cap_gpu_bound = cap.gpu_bound;
        sh->hooks.cap_fps = cap.cap_fps; sh->hooks.cap_game_fps = cap.game_fps;
        sh->hooks.cap_present_to_done_ms = cap.present_to_done_ms; sh->hooks.cap_start_to_done_ms = cap.start_to_done_ms;
        sh->hooks.cap_wait_ms = cap.wait_ms; sh->hooks.cap_queued_pct = cap.queued_pct;
    }
    if (!queue || queue->get_device()->get_api() != device_api::vulkan) return;
    g_finish_present_seen = true;
    const PendingVk pending = g_pending_vk;
    g_pending_vk = {};
    // Signalled on the queue the copy was submitted to (ReShade's), after that submission.
    if (g_producer && pending.token) g_producer->finish_present_vk(pending.queue, pending.token);
}

// reshade_present runs after ReShade has drawn its effects and menu, so the captured frame (which
// the presenter shows on top of the game) still contains the ReShade UI.
void on_reshade_present(effect_runtime* runtime) {
    g_frame_presented.store(true, std::memory_order_release);
    command_queue* queue = runtime->get_command_queue();
    if (!g_producer || !g_producer->ready() || !queue) return;
    // (the game's ReShade effects on the presenter's picture: its preset handed over, its own effects off while the presenter draws them)
    fw::output_effects::after_present(runtime, g_producer->shared(), presenter_running(), g_in_process_running);
    if (queue->get_device()->get_api() == device_api::vulkan) {
        if (!g_producer->shared()->game_vulkan) InterlockedExchange(&g_producer->shared()->game_vulkan, 1);
        if (g_producer->vulkan()) present_vulkan(runtime, queue);
        return;
    }
    if (queue->get_device()->get_api() == device_api::d3d11) {
        // The immediate context: the copy, then the fence signal after it (the presenter waits for that).
        if (!g_producer->d3d11()) return;
        auto* context = reinterpret_cast<ID3D11DeviceContext*>(queue->get_native());
        const auto token = g_producer->begin_present_d3d11(reinterpret_cast<ID3D11Resource*>(runtime->get_current_back_buffer().handle), context);
        g_producer->finish_present_d3d11(context, token);
        if (token && g_producer->shared()->settings.enabled && !presenter_running()) launch_presenter();
        return;
    }
    if (queue->get_device()->get_api() != device_api::d3d12) return;
    fw::push_event(g_producer->shared(), fw::kEvImage, reinterpret_cast<std::uintptr_t>(runtime), runtime->get_current_back_buffer().handle);
    fw::install_streamline_hooks(g_producer.get());  // no-op once everything is hooked
    fw::install_ngx_hooks(g_producer.get());
    fw::install_ffx_hooks(g_producer.get());
    static unsigned probe_counter = 0;
    if ((probe_counter++ % 120) == 0) fw::probe_streamline_features();
    // The presenter's verdict on the game's own camera is remembered per game (until the next update).
    static LONG remembered_check = -1;
    const LONG check = g_producer->shared()->game_camera_check;
    if (remembered_check >= 0 && check != remembered_check) {
        const char value[2] = {static_cast<char>('0' + std::clamp<LONG>(check, 0, 2)), 0};
        reshade::set_config_value(nullptr, "FrameWarp", "GameCameraCheck", static_cast<const char*>(value));
    }
    remembered_check = check;
    auto* bb = reinterpret_cast<ID3D12Resource*>(runtime->get_current_back_buffer().handle);
    command_list* cl = queue->get_immediate_command_list();
    const auto token = g_producer->begin_present(bb, reinterpret_cast<ID3D12GraphicsCommandList*>(cl->get_native()));
    queue->flush_immediate_command_list();
    g_producer->finish_present(reinterpret_cast<ID3D12CommandQueue*>(queue->get_native()), token);
    // (with the game's frame generation on, frames are handed over where its images are made, not here)
    if ((token || g_producer->generation_active()) && g_producer->shared()->settings.enabled && !presenter_running()) launch_presenter();
}

const char* format_name(std::uint32_t f) {
    switch (f) {
        case 0: return "-";
        case DXGI_FORMAT_R32G8X24_TYPELESS: return "R32G8X24_TYPELESS";
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return "D32S8";
        case DXGI_FORMAT_R32_TYPELESS: return "R32_TYPELESS";
        case DXGI_FORMAT_D32_FLOAT: return "D32";
        case DXGI_FORMAT_R24G8_TYPELESS: return "R24G8_TYPELESS";
        case DXGI_FORMAT_R16G16_FLOAT: return "RG16F";
        case DXGI_FORMAT_R32G32_FLOAT: return "RG32F";
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return "RGBA16F";
        case DXGI_FORMAT_R10G10B10A2_UNORM: return "RGB10A2";
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return "RGB10A2_TYPELESS";
        case DXGI_FORMAT_R8G8B8A8_UNORM: return "RGBA8";
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return "RGBA8_TYPELESS";
        case DXGI_FORMAT_B8G8R8A8_UNORM: return "BGRA8";
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return "BGRA8_TYPELESS";
        case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10F";
        default: return nullptr;
    }
}

// An option's explanation, shown while the mouse rests on it (keeps the panel compact).
void hint(const char* text) {
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) return;
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 36.0f);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}
// ...and of a setting the current path does not read (why: the reason, shown under it; null: in use - the plain hint).
void hint(const char* text, const char* why) {
    if (!why) { hint(text); return; }
    const std::string both = std::string(text) + "\n\nNot in use now: " + why + ".";
    hint(both.c_str());
}

// Which settings the panel shows: true hides one. A hidden setting keeps working at its value - its default, or what
// ReShade.ini remembers - and "Reset all settings to defaults" still resets it; set its flag to false to show it again.
// Hidden (2026-11-06, user): what works on its default and has no reason to be touched now. [FrameWarp] ShowAllSettings=1
// shows them all (development).
struct HiddenFromUi {
    bool rotation_extrapolation = true;
    bool auto_latency = false;
    bool edge_limit = false;            // (Auto latency 5, "Newest camera input possible")
    bool latency_smoothness = true;     // (the manual latency slider, Auto latency off)
    bool floor_release = true;
    bool max_extrapolation = true;
    bool manual_mouse_gain = true;
    bool present_lead = true;
    bool frame_cap = false;
    bool gpu_priority = true;
    bool warp_engine = true;
    bool forward_splat = true;
    bool background_memory = true;
    bool memory_resolution = true;
    bool edge_fill = false;
    bool keep_hud_still = true;         // (HUD-less + UI tags)
    bool keep_still = true;             // (HUD / character / weapon)
    bool near_camera_rule = true;
    bool follow_share = true;
    bool share_from_input = true;
    bool stretch = true;
    bool turn_rule = true;              // (keep still what the camera turns around)
    bool hold_whole_character = true;
    bool hold_reticles = true;
    bool find_hud = true;
    bool game_hud_layers = true;
    bool hud_learn = true;
    bool fill_behind_hud = true;
    bool force_borderless = false;
    bool invert_warp = true;
    bool even_pacing = true;            // (controller; on by default)
    bool whole_pixels = true;           // (XPAR engine; on by default)
};
constexpr HiddenFromUi kHiddenFromUi;
bool shown_in_ui(bool hidden) {
    static const bool all = [] {
        char value[8] = {};
        size_t size = sizeof(value);
        return reshade::get_config_value(nullptr, "FrameWarp", "ShowAllSettings", value, &size) && value[0] == '1';
    }();
    return !hidden || all;
}

void draw_overlay(effect_runtime*) {
    struct SaveAfter {  // (when the panel is drawn: what was changed in it is remembered)
        ~SaveAfter() { if (g_producer && g_producer->shared()) save_persisted(g_producer->shared()->settings); }
    } save_after;
    if (!g_producer || !g_producer->shared()) { ImGui::TextUnformatted("Shared memory unavailable."); return; }
    auto& sh = *g_producer->shared();
    auto& s = sh.settings;
    auto& h = sh.hooks;
    auto& p = sh.presenter;
    // The panel's size (Settings::ui_scale, 1 .. 4 times): its font drawn bigger - the controls, sized by the font, with it.
    // ReShade's own windows stay as they are.
    struct PanelScale {
        bool pushed = false;
        explicit PanelScale(float k) {
            if (!(k > 1.001f)) return;
            ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * std::min(k, 4.0f));
            pushed = true;
        }
        ~PanelScale() { if (pushed) ImGui::PopFont(); }
    } panel_scale(s.ui_scale);
    {
        // Pulled out of ReShade's bar, the panel stays a loose window in the next sessions; docked again, a tab
        // (dock_panel_by_default). What is remembered is how the panel is, once it has been that way for a few
        // draws in a row - not a change seen happening: a tab that is not the open one is not drawn at all, so a
        // tab pulled straight out of the bar is first seen here when it is already loose.
        static int saved = -1, seen = -1, streak = 0;
        if (saved < 0) {
            char choice[8] = "";
            size_t choice_size = sizeof(choice);
            saved = reshade::get_config_value(nullptr, "FrameWarp", "PanelDocked", choice, &choice_size) && choice[0] == '0' ? 0 : 1;
        }
        const int docked = ImGui::IsWindowDocked() ? 1 : 0;
        streak = docked == seen ? streak + 1 : 0;
        seen = docked;
        if (streak >= 10 && docked != saved) {
            reshade::set_config_value(nullptr, "FrameWarp", "PanelDocked", docked ? "1" : "0");
            saved = docked;
        }
    }
    ImGui::TextDisabled("XPAR (xPoiler's Asynchronous Reprojection) " FW_VERSION);

    bool enabled = s.enabled != 0;
    // Label follows the refresh rate the presenter measures on the overlay's display.
    char enable_label[64] = "Enable reprojection###enable";
    if (p.pid && p.display_hz > 1.0f)
        std::snprintf(enable_label, sizeof(enable_label), "Enable reprojection (%.0f Hz)###enable", p.display_hz);
    if (ImGui::Checkbox(enable_label, &enabled)) s.enabled = enabled;
    ImGui::SameLine();
    bool original = s.show_original != 0;
    if (ImGui::Checkbox("Show original (A/B)", &original)) s.show_original = original;
    {
        static const char* const kCorners[] = {"Off", "Top left", "Top right", "Bottom left", "Bottom right"};
        int corner = static_cast<int>(std::min<std::uint32_t>(s.fps_counter, 4u));
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9.0f);
        if (ImGui::Combo("Frame counter", &corner, kCorners, 5)) s.fps_counter = static_cast<std::uint32_t>(corner);
        hint("The presenter's own counter in a corner of the picture: GAME - the game's frames a second XPAR takes in; WITH FG - "
             "only while the game's own frame generation runs: its frames a second with the generated images; OUT - the "
             "refreshes a second it shows. Drawn by XPAR on its own picture, which covers the game's window - counters drawn into "
             "the game (the Steam overlay's, for one) stay under it. Remembered per game.");
        ImGui::BeginDisabled(s.fps_counter == 0);
        static const char* const kSizes[] = {"1x", "2x", "3x", "4x"};
        int size = static_cast<int>(std::clamp<std::uint32_t>(s.fps_counter_scale, 1u, 4u)) - 1;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 4.0f);
        if (ImGui::Combo("Size###fps_size", &size, kSizes, 4)) s.fps_counter_scale = static_cast<std::uint32_t>(size + 1);
        hint("How big the frame counter is drawn: 1x its usual size up to 4x. Kept over updates.");
        bool latency = s.latency_counter != 0;
        if (ImGui::Checkbox("Latency under the frame counter", &latency)) s.latency_counter = latency;
        ImGui::EndDisabled();
        hint("Two more rows under the frame counter (ms, the medians of the last second):\n"
             "FT - the game's frame time: how long the game takes for one frame (1000 / GAME).\n"
             "XPAR - what the warp adds (+) or takes off (-) against the game's own latency. Negative: the warp shows a newer "
             "camera than the game's frame has. Blank while nothing is warped or the display's timing is not measured.\n"
             "Off by default; remembered per game.");
        float ui = std::clamp(s.ui_scale, 1.0f, 4.0f);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9.0f);
        // (applied when released: the panel growing under the mouse while dragging would move the slider away from it)
        static float dragging = 0.0f;
        if (ImGui::SliderFloat("Panel size", dragging > 0.0f ? &dragging : &ui, 1.0f, 4.0f, "%.2fx")) {
            if (dragging <= 0.0f) dragging = ui;
        }
        if (dragging > 0.0f && !ImGui::IsItemActive()) { s.ui_scale = std::clamp(dragging, 1.0f, 4.0f); dragging = 0.0f; }
        hint("This panel's text and controls, 1x up to 4x. Kept over updates.");
    }
    {
        bool on = s.reshade_on_output != 0;
        if (ImGui::Checkbox("ReShade effects on XPAR's picture", &on)) s.reshade_on_output = on;
        hint("The game's ReShade effects drawn on the picture XPAR shows, every refresh, and switched off in the game meanwhile. Without "
             "it they are missing whenever XPAR takes the game's picture before ReShade draws them: the game's picture without its HUD, "
             "and frame generation's images. Costs the effects' GPU time once a refresh instead of once a game frame. While the ReShade "
             "menu is open the game draws them as usual. Depth-based effects get no depth on XPAR's picture. Takes effect when the "
             "presenter starts. Remembered per game.");
        if (on && presenter_running()) {
            const char* note = p.reshade_note[0] ? p.reshade_note : "";
            switch (p.reshade_state) {
                case 0: ImGui::TextDisabled("  Applies from the presenter's next start."); break;
                case 1: ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "  Not available: %s", note); break;
                case 2:
                    if (fw::output_effects::old_feed_effect())
                        ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "  Not drawing: XPAR.fx is the old XPAR effect - install XPAR again (it brings XPAR.addonfx).");
                    else ImGui::TextDisabled("  Not drawing: %s", sh.reshade_fx_active ? "loading effects, or the picture not shown" : "no effect is on in the game");
                    break;
                default:
                    if (p.reshade_gpu_ms > 0.0f) ImGui::TextDisabled("  Drawn each refresh: %.2f ms of GPU time%s", p.reshade_gpu_ms,
                                                                   fw::output_effects::game_effects_off() ? "" : " (the game draws its own too: menu open)");
                    else ImGui::TextDisabled("  Drawn each refresh.");
            }
        }
    }

    const bool alive = presenter_running();
    ImGui::Text("Presenter: %s", alive ? "running" : "not running");
    if (alive && p.hardware_scheduling == 1)
        ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f),
                           "Hardware-accelerated GPU scheduling is OFF: output may not reach the refresh rate.\n"
                           "Turn it on in Windows Settings > System > Display > Graphics, then restart the PC.");
    if (alive && p.frame_generation == 1)
        ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f),
                           "Frame generation is on in the game and XPAR cannot use this kind: XPAR is paused. It uses\n"
                           "DLSS and FSR 3.1 frame generation with its own warp engine; otherwise turn frame generation off.");
    else if (alive && p.frame_generation == 2)
        ImGui::TextDisabled("Frame generation: XPAR shows the game's generated images, each moved to the current camera");
    if (alive && p.memory_guard >= 3)
        ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f),
                           "Not enough video memory for XPAR next to the game: XPAR is paused, the game is shown as it is.\n"
                           "It starts again by itself once there is room. Lower the game's texture quality to make room.");
    else if (alive && p.memory_guard)
        ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "Video memory is short: XPAR let go of %s to stay within it.",
                           p.memory_guard >= 2 ? "the sight reticle layers and the background memory" : "the sight reticle layers");
    // (VramRetryOnToggle, on by default - dev/PLAN_vram_retry.md: reprojection off and on again retries at once - the presenter's
    // MemoryGuard::retry. The key reaches this process's environment at the presenter's launch - see launch_presenter)
    if (alive && p.memory_guard) {
        static int vram_retry = -1, vram_retry_frames = 0;
        if (vram_retry < 0 || ++vram_retry_frames % 300 == 0) {
            wchar_t v[4]{};
            vram_retry = GetEnvironmentVariableW(L"FW_VRAM_RETRY", v, 4) && v[0] == L'0' ? 0 : 1;
        }
        if (vram_retry) ImGui::TextDisabled("To try again now, turn reprojection off and on.");
    }
    if (alive && p.vram_pressure && p.memory_guard < 3) {
        if (p.vram_adapter_mb > 0 && p.vram_adapter_size_mb > 0)
            ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "Video memory is nearly full (%.1f of %.1f GB in use): the game and XPAR don't both fit,",
                               p.vram_adapter_mb / 1024.0f, p.vram_adapter_size_mb / 1024.0f);
        else
            ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "Video memory is nearly full: the game and XPAR don't both fit,");
        ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "which makes both stutter. Lower the game's texture quality or resolution, or turn off frame generation.");
    }
    if (alive && p.outside_cap_fps)
        ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f),
                           "XPAR's output seems held up at %u fps by a frame rate limiter outside XPAR. On NVIDIA GPUs it is usually\n"
                           "\"Background Application Max Frame Rate\": XPAR's window is never the focused one, so it counts as a background\n"
                           "application. Turn it off in the NVIDIA Control Panel > Manage 3D settings (for all programs, or for\n"
                           "FrameWarpPresenter.exe and this game). Other frame rate limiters can do the same.", p.outside_cap_fps);
    if (fw::reshade_feed_status()[0]) ImGui::TextWrapped("%s", fw::reshade_feed_status());
    // (the upscaler's path: where the camera comes from - the feed says it in its own status above)
    else if (alive && g_producer && g_producer->game_depth_seen() && sh.game_camera_check != 1) {
        if (g_producer->upscaler_camera_estimated()) {
            const LONG share = sh.camera_share;
            if (share > 0) ImGui::TextWrapped("Depth and motion vectors from the game's upscaler. Camera found in the game (used on %ld%% of frames).", share);
            else ImGui::TextWrapped("Depth and motion vectors from the game's upscaler. Camera estimated.");
        } else {
            ImGui::TextWrapped("Camera, depth and motion vectors handed over by the game.");
        }
    }
    if (sh.game_camera_check == 1)
        ImGui::TextDisabled("Camera: estimated from the motion vectors (the game's own camera data does not match them)");
    if (alive && p.estimate_unreliable_pct)
        ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "Camera estimate unreliable lately (%u%% of frames unexplained): the camera model does not learn from it meanwhile",
                           p.estimate_unreliable_pct);
    if (!alive && ImGui::Button("Start presenter")) { g_presenter_launched = false; launch_presenter(); }
    if (alive) {
        ImGui::Text("Output %.1f fps | game %.1f fps | warp GPU %.2f ms | source age %.1f ms",
                    p.output_fps, p.source_fps, p.warp_gpu_ms, p.source_age_ms);
        ImGui::TextWrapped("%s", p.message);
    }

    if (ImGui::Button("Reset all settings to defaults")) reset_all_settings(s);
    hint("Every XPAR setting back to its default, for this game too (remembered). Enable reprojection and the learned "
         "camera model stay (Reset camera model is below).");
    if (ImGui::CollapsingHeader("Camera motion", ImGuiTreeNodeFlags_DefaultOpen)) {
        bool mouse = s.use_mouse != 0;
        if (ImGui::Checkbox("Raw mouse drives rotation", &mouse)) s.use_mouse = mouse;
        bool controller = s.use_controller != 0;
        if (ImGui::Checkbox("Controller right stick drives rotation", &controller)) {
            s.use_controller = controller;
            reshade::set_config_value(nullptr, "FrameWarp", "Controller", controller ? "1" : "0");
        }
        bool even = s.even_pacing != 0;
        if (shown_in_ui(kHiddenFromUi.even_pacing)) {
        if (ImGui::Checkbox("Even pacing (controller)", &even)) s.even_pacing = even;
        hint("While the right stick turns the camera, the turn shown follows the stick, matched to the game's camera over its "
             "last frames, instead of when each game frame arrived: even at any frame rate, also in games whose frames carry "
             "uneven game time (fixed simulation steps). Off: the turn between game frames, as they came. The mouse is "
             "unaffected either way.");
        }
        if (shown_in_ui(kHiddenFromUi.rotation_extrapolation)) ImGui::SliderFloat("Rotation extrapolation", &s.rotation_extrapolation, 0.0f, 1.0f);
        static const char* const kAutoModes[] = {"Off (manual slider)", "Auto (1/2, 1/4 without HUD layers, 1 without DLSS/FSR)", "1 game frame", "1/2 game frame",
                                                 "1/4 game frame", "Newest camera input possible (worse artifacts)",
                                                 "Balanced mode (clean edges, default)", "No latency added or removed by XPAR"};
        static const std::uint32_t kAutoValues[] = {0, 3, 1, 2, 4, 5, 6, 7};
        int auto_index = 0;
        for (int i = 0; i < 8; ++i) if (kAutoValues[i] == s.auto_prediction) auto_index = i;
        if (shown_in_ui(kHiddenFromUi.auto_latency)) {
        if (ImGui::Combo("Auto latency", &auto_index, kAutoModes, 8)) s.auto_prediction = kAutoValues[auto_index];
        hint("How far behind the newest camera the view is shown. Auto: between the game's last frames (smoothest). "
             "Newest camera input possible: the lowest latency - your mouse or stick input up to this moment, always (No edge limit, on by "
             "default) - at the cost of more artifacts: a fast turn uncovers more at the screen's edge and widens what the warp "
             "has to bend beside the character or weapon. Balanced mode: your mouse or stick input up to this moment whenever that shows "
             "nothing the game has not rendered, down to one game frame back during fast turns, so the screen's edges stay "
             "clean (what the warp reveals then comes from the game's last frames: keep Background memory on). No latency "
             "added or removed by XPAR: the turn exactly as old as the game's own frames are when they are done - the XPAR row under the frame "
             "counter at 0 - while turning and while the frame time swings; in fast turns the screen's edge needs the edge fill.");
        }
        if (s.auto_prediction == 5 && shown_in_ui(kHiddenFromUi.edge_limit)) {
            bool unlimited = s.edge_unlimited != 0;
            if (ImGui::Checkbox("No edge limit", &unlimited)) s.edge_unlimited = unlimited;
            hint("On (default): always your mouse or stick input up to this moment, however much a fast turn uncovers at the screen's edge. "
                 "Off: held back as far as the limit below needs.");
            if (unlimited) ImGui::BeginDisabled();
            ImGui::SliderFloat("Extra uncovered edge (% of width)", &s.edge_limit_pct, 0.0f, 25.0f, "%.1f");
            if (unlimited) ImGui::EndDisabled();
            hint("How much more of the screen's edge a fast turn may uncover than with Auto latency. 0: no more than Auto - "
                 "the camera as of now whenever that adds no edge, held back during fast turns.");
        }
        const bool auto_latency = s.auto_prediction != 0;
        if (auto_latency && shown_in_ui(kHiddenFromUi.auto_latency)) {
            ImGui::SameLine();
            ImGui::TextDisabled("%.1f ms (game frame %.1f ms)", p.effective_prediction_ms, p.frame_interval_ms);
        }
        // (hidden only while Auto latency sets it: with Auto latency Off it is the latency - GitHub issue, 2026-11-24)
        if (shown_in_ui(kHiddenFromUi.latency_smoothness) || (!auto_latency && shown_in_ui(kHiddenFromUi.auto_latency))) {
            if (auto_latency) ImGui::BeginDisabled();
            ImGui::SliderFloat("Latency <-> smoothness (ms)", &s.prediction_ms, -40.0f, 30.0f, "%.0f");
            if (auto_latency) ImGui::EndDisabled();
            hint("Negative: smoother, adds that much delay | positive: predicts further ahead.");
        }
        // (only where a measured orbit is in use: the only place it acts)
        if (alive && p.orbit_in_use && shown_in_ui(kHiddenFromUi.floor_release)) {
            bool floor_release = s.floor_release != 0;
            if (ImGui::Checkbox("Let the ground around the character move with the orbit", &floor_release)) s.floor_release = floor_release;
            hint("\"Keep still what the camera turns around\" no longer holds the ground around the character - it barely "
                 "moves on screen in an orbit too, but the warp around the measured pivot moves it right. Only shown, and only "
                 "acting, while turns are predicted around a measured orbit pivot; near the pivot's distance. Remembered per game.");
        }
        if (shown_in_ui(kHiddenFromUi.max_extrapolation)) ImGui::SliderFloat("Max extrapolation (ms)", &s.max_horizon_ms, 0.0f, 200.0f, "%.0f");
        ImGui::Separator();
        ImGui::Text("Camera model  yaw: %s gain %.3g mrad/count, smoothing %.0f ms, quality %.2f",
                    p.calibrated_x ? "fitted" : "learning", p.gain_x * 1000.0f, p.tau_x_ms, p.fit_quality_x);
        ImGui::Text("            pitch: %s gain %.3g mrad/count, smoothing %.0f ms, quality %.2f",
                    p.calibrated_y ? "fitted" : "learning", p.gain_y * 1000.0f, p.tau_y_ms, p.fit_quality_y);
        ImGui::Text("Input delay %.0f ms | game latency %.1f ms", p.delay_ms, p.latency_ms);  // (no orbit pivot since 2.2)
        if (!p.controller)
            ImGui::TextDisabled("Controller: none connected (XInput)");
        else if (p.stick_gain_x == 0.0f && p.stick_gain_y == 0.0f)
            ImGui::Text("Controller: connected, learning how the right stick turns the camera");
        else
            ImGui::Text("Controller: yaw %.2f rad/s (curve %.0f), pitch %.2f rad/s (curve %.0f) at full stick%s", p.stick_gain_x, p.stick_power_x,
                        p.stick_gain_y, p.stick_power_y, s.use_controller ? "" : " (learned, not applied: option off)");
        if (ImGui::Button("Reset camera model")) ++s.reset_calibration;
        bool manual = s.manual_gain != 0;
        if (shown_in_ui(kHiddenFromUi.manual_mouse_gain) && ImGui::Checkbox("Manual mouse gain", &manual)) s.manual_gain = manual;
        if (manual && shown_in_ui(kHiddenFromUi.manual_mouse_gain)) {
            float gx = s.manual_gain_x * 1000.0f, gy = s.manual_gain_y * 1000.0f;
            if (ImGui::SliderFloat("Yaw mrad/count", &gx, -5.0f, 5.0f, "%.4f")) s.manual_gain_x = gx / 1000.0f;
            if (ImGui::SliderFloat("Pitch mrad/count", &gy, -5.0f, 5.0f, "%.4f")) s.manual_gain_y = gy / 1000.0f;
            ImGui::SliderFloat("Input delay (ms)", &s.manual_delay_ms, -20.0f, 60.0f, "%.1f");
        }
    }

    if (ImGui::CollapsingHeader("Latency", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (shown_in_ui(kHiddenFromUi.present_lead)) {
            bool auto_lead = s.present_lead_auto != 0;
            if (ImGui::Checkbox("Automatic present lead", &auto_lead)) s.present_lead_auto = auto_lead;
            hint("Renders each refresh as late as the warp still makes it in time (measured), for the freshest camera.");
            if (auto_lead && alive && p.present_lead_ms > 0.0f) { ImGui::SameLine(); ImGui::TextDisabled("(now %.1f ms)", p.present_lead_ms); }
            if (auto_lead) ImGui::BeginDisabled();
            ImGui::SliderFloat("Present lead (ms)", &s.present_lead_ms, 0.0f, 7.0f, "%.1f");
            if (auto_lead) ImGui::EndDisabled();
            hint("Manual: render this long before the next refresh; 0 = right after the previous one.");
        }
        bool cap = s.frame_cap != 0;
        if (shown_in_ui(kHiddenFromUi.frame_cap) && ImGui::Checkbox("Prevent GPU queueing", &cap)) s.frame_cap = cap;
        hint("Not a frame rate limit you set: XPAR finds by itself the rate the game's GPU sustains and holds the game just "
             "below it, so no frame waits in the GPU's queue and the game reads input later (what NVIDIA Reflex does). Stands "
             "aside by itself while the game's Reflex is on; while the GPU is the limit it holds the game to one frame queued instead "
             "(holding it to a rate would only cost frames). Remembered per game.");
        if (cap && shown_in_ui(kHiddenFromUi.frame_cap)) {
            const fw::FrameCapStatus st = fw::frame_cap_status();
            ImGui::SameLine();
            if (st.reflex)
                ImGui::TextDisabled("(off: the game's Reflex is on)");
            else if (st.gpu_bound)
                ImGui::TextDisabled("(the GPU is the limit: one frame queued at most | game %.1f fps, GPU done %.1f ms after present)",
                                    st.game_fps, st.present_to_done_ms);
            else if (st.active && st.game_fps < 0.97f * st.cap_fps)  // (the cap rises while no queue forms: a game locked lower never reaches it)
                ImGui::TextDisabled("(cap %.1f fps, not reached: the game runs at %.1f | GPU done %.1f ms after present | held %.1f ms)", st.cap_fps,
                                    st.game_fps, st.present_to_done_ms, st.wait_ms);
            else if (st.active)
                ImGui::TextDisabled("(game held to %.1f fps, now %.1f | GPU done %.1f ms after present | held %.1f ms)", st.cap_fps, st.game_fps,
                                    st.present_to_done_ms, st.wait_ms);
            else
                ImGui::TextDisabled("(measuring; off during frame generation, not for Vulkan yet)");
        }
        if (p.lat_age_ms > 0.0f)
            ImGui::Text("Latency: camera shown %.1f ms behind | present to screen %.1f ms | camera age on screen %.1f ms | presents queued %.1f",
                        p.lat_behind_ms, p.lat_display_ms, p.lat_age_ms, p.presents_queued);
        static const char* const kPriorities[] = {"Realtime (default)", "High", "Normal"};
        int priority = s.gpu_priority <= 2 ? static_cast<int>(s.gpu_priority) : 0;
        if (shown_in_ui(kHiddenFromUi.gpu_priority) && ImGui::Combo("Presenter GPU priority", &priority, kPriorities, 3)) {
            s.gpu_priority = static_cast<std::uint32_t>(priority);
            reshade::set_config_value(nullptr, "FrameWarp", "GpuPriority", priority);
        }
    }

    if (ImGui::CollapsingHeader("Warp", ImGuiTreeNodeFlags_DefaultOpen)) {
        static const char* const kEngines[] = {"NVIDIA Latewarp", "XPAR (default)"};
        // NVIDIA Latewarp is optional: only selectable once the presenter reports it ready.
        const bool latewarp = sh.presenter.latewarp == 2;
        int engine = latewarp && s.warp_engine != 1 ? 0 : 1;
        if (shown_in_ui(kHiddenFromUi.warp_engine)) {
            ImGui::BeginDisabled(!latewarp);
            if (ImGui::Combo("Warp engine", &engine, kEngines, 2)) s.warp_engine = static_cast<std::uint32_t>(engine);
            ImGui::EndDisabled();
        }
        // What the current path reads (2026-11-10, user: a setting the warp does not use now is greyed, its explanation says
        // why). Each reason checked against the presenter: main.cpp's per-frame calls, Renderer::build_no_warp_mask and
        // own_warp. The continuous warp (ContinuousWarp) and the forward splat change none of these: both read the shares, the
        // stretch, the memory, the edge fill, the HUD fill and the reticle layer.
        const bool latewarp_used = latewarp && s.warp_engine != 1;  // (main.cpp: the XPAR engine = warp_engine 1 or Latewarp not ready)
        const bool attached = s.keep_attached != 0, hud_kept = s.no_warp_mask != 0;
        const bool sharing = attached && s.follow_share != 0;
        // (the game hands its HUD over - HUD-less picture + UI layer: the presenter builds no HUD mask, see hud_source)
        const bool hud_from_game = alive && p.hud_source == 1;
        const char* const why_engine = latewarp_used ? "NVIDIA Latewarp is the warp engine" : nullptr;
        const char* const why_character = !attached ? "\"Keep still\" leaves out the character/weapon" : nullptr;
        const char* const why_shared = sharing ? "\"Character/weapon by how much it follows the turn\" is on - each spot moves by its share instead" : nullptr;
        const char* const why_hud = !hud_kept ? "\"Keep still\" leaves out the HUD"
                                  : hud_from_game ? "the game hands its HUD over (HUD-less picture + UI layer) - nothing to find" : nullptr;
        // (no mask - neither the HUD nor the character/weapon kept: no memory is made, nor read - update_memory and own_warp's remembered)
        const bool any_mask = attached || (hud_kept && !hud_from_game);
        auto first = [](std::initializer_list<const char*> whys) -> const char* {
            for (const char* w : whys) if (w) return w;
            return nullptr;
        };
        bool splat = s.warp_splat != 0;
        if (shown_in_ui(kHiddenFromUi.forward_splat)) {
            ImGui::BeginDisabled(why_engine != nullptr);
            if (ImGui::Checkbox("Forward-splat warp (XPAR engine)", &splat)) s.warp_splat = splat;
            ImGui::EndDisabled();
            hint("Every point of the game's frame is placed where your camera now sees it, the nearest one winning, and what "
                 "nothing reaches is filled from the scenery behind: near objects keep their shape and edges are not doubled "
                 "when strafing. Off (the default): the warp searches from each pixel of the screen - about a third less GPU time "
                 "per refresh, a weapon's or character's outline a little less exact. Remembered per game.", why_engine);
        }
        // (A/B, 2.4 development - Settings::object_interp: not hidden, it is there to be compared in game)
        {
            // (the game's own frame generation on: its images are shown instead, or XPAR is paused - the presenter skips this then)
            const char* const why = first({why_engine, !s.follow_share ? "\"Character/weapon by how much it follows the turn\" is off" : nullptr,
                                           alive && p.frame_generation != 0 ? "the game's own frame generation is on" : nullptr});
            // (2: the two frames blended - the only mode offered. 1, the newest frame shifted, is left in the presenter for comparison:
            // the ini key alone)
            bool objects = s.object_interp != 0;
            ImGui::BeginDisabled(why != nullptr);
            // (named "Interpolate moving objects between game frames (XPAR engine)" until 2026-11-18 - user)
            if (ImGui::Checkbox("XPAR Frame Generation", &objects)) s.object_interp = objects ? 2u : 0u;
            ImGui::EndDisabled();
            hint("Moving objects interpolated between game frames (XPAR engine). Characters, the first-person weapon and whatever else moves on its own are shown at every refresh where they "
                 "were at that moment: the game's last two frames blended along the motion, what a mover uncovers taken from the "
                 "frame before - instead of stepping at the game's frame rate. Needs the game's motion vectors. With a still "
                 "camera every refresh is drawn then (more GPU time). Not with the game's own frame generation, whose images "
                 "move them already. On by default; remembered per game.", why);
        }
        bool memory = s.background_memory != 0;
        const char* const why_memory = first({why_engine, !any_mask ? "\"Keep still\" is Off - the memory is kept only with something kept still" : nullptr,
                                              alive && p.memory_guard >= 2 ? "video memory is short - the memory guard let it go" : nullptr});
        if (shown_in_ui(kHiddenFromUi.background_memory)) {
            ImGui::BeginDisabled(why_memory != nullptr);
            if (ImGui::Checkbox("Background memory for uncovered areas (XPAR engine)", &memory)) {
                s.background_memory = memory;
                reshade::set_config_value(nullptr, "FrameWarp", "BackgroundMemory", memory ? "1" : "0");
            }
            ImGui::EndDisabled();
            hint("Beside the character/weapon, behind the HUD and at the screen edges: the scenery as last seen there, when recent.", why_memory);
        }
        if (shown_in_ui(kHiddenFromUi.memory_resolution)) {
            const char* const why = first({why_memory, !memory ? "background memory is off" : nullptr});
            ImGui::BeginDisabled(why != nullptr);
            static const char* const kMemoryResolutions[] = {"Full", "1/2", "1/4 (default)"};
            int memory_res = static_cast<int>(std::min<std::uint32_t>(s.memory_resolution, 2));
            if (ImGui::Combo("Background memory resolution", &memory_res, kMemoryResolutions, 3)) s.memory_resolution = static_cast<std::uint32_t>(memory_res);
            ImGui::EndDisabled();
            hint("The resolution the background memory keeps the scenery at, against the game's picture: full fills behind the HUD, "
                 "the character and the screen edges as sharp as the scenery around them, for about 4x the video memory (about "
                 "415, 105 and 26 MB at 4K for full, 1/2 and 1/4) and more GPU time; 1/2 and 1/4 are softer where they fill. "
                 "Remembered per game.", why);
        }
        if (shown_in_ui(kHiddenFromUi.edge_fill)) {
            ImGui::BeginDisabled(why_engine != nullptr);
            static const char* const kEdgeFills[] = {"Extended edge pixels", "Soft", "Dithered (default)"};
            int edge_fill = static_cast<int>(std::min<std::uint32_t>(s.edge_fill, 2));
            if (ImGui::Combo("Uncovered screen edges (XPAR engine)", &edge_fill, kEdgeFills, 3)) s.edge_fill = static_cast<std::uint32_t>(edge_fill);
            ImGui::EndDisabled();
            hint("What a fast turn uncovers past the edge of the game's frame, where background memory has nothing: soft blurs "
                 "the scenery along the edge more the further out, slightly less saturated; extended edge pixels repeat the "
                 "edge (sharper close to it, streaks further out); dithered shows the game's frame as it is there, mixed into "
                 "the warped picture in a fine pattern near the edge - noisy, not smeared. Remembered per game.", why_engine);
        }
        if (shown_in_ui(kHiddenFromUi.whole_pixels)) {
            ImGui::BeginDisabled(why_engine != nullptr);
            bool whole = s.whole_pixels != 0;
            if (ImGui::Checkbox("Whole pixels (XPAR engine)", &whole)) s.whole_pixels = whole;
            ImGui::EndDisabled();
            hint("The warped picture takes the nearest of the game's own pixels, never a blend of neighbours: as sharp as the "
                 "game's frame on every refresh. Off: blended (bilinear) - fine detail softens by how far between pixels the "
                 "warp lands, so a turn can go sharp and soft with its speed. On, things sit up to half a pixel from their exact "
                 "place. Remembered per game.", why_engine);
        }
        if (!latewarp && shown_in_ui(kHiddenFromUi.warp_engine))
            ImGui::TextDisabled("NVIDIA Latewarp is not installed (optional: nvngx_latewarp.dll, NVIDIA GPUs only)");
        bool ui = s.use_ui_tags != 0;
        if (shown_in_ui(kHiddenFromUi.keep_hud_still) && ImGui::Checkbox("Keep HUD still (HUD-less + UI tags)", &ui)) s.use_ui_tags = ui;
        // What is kept unwarped: the HUD (detected in games without HUD layers) and what moves with the
        // camera (third-person character, first-person weapon).
        static const char* const kKeepStill[] = {"HUD + character/weapon (default)", "HUD only", "Character/weapon only", "Off"};
        int keep = s.no_warp_mask ? (s.keep_attached ? 0 : 1) : (s.keep_attached ? 2 : 3);
        if (shown_in_ui(kHiddenFromUi.keep_still)) {
            if (ImGui::Combo("Keep still", &keep, kKeepStill, 4)) {
                s.no_warp_mask = keep == 0 || keep == 1;
                s.keep_attached = keep == 0 || keep == 2;
            }
            hint("What moves with the camera (third-person character, first-person weapon) is not warped and moves at the game's "
                 "frame rate; the HUD is detected in games without HUD layers.");
        }
        // (the character/weapon's settings stay listed when it is left out - greyed, as every setting the path does not read)
        if (attached) {
            if (p.mv_scale_x == 0.0f) ImGui::TextDisabled("Character/weapon: starts after a few seconds of turning the camera");
            else if (alive) ImGui::TextDisabled(p.character_source == 1 ? "Character: found through the game's depth buffer"
                                                                        : "Character: estimated from the motion");
        }
        {
            // (both rules mark what the analysis finds attached to the camera - cs_analyze - which the share reads too: cs_share_up)
            bool near_rule = s.near_camera_rule != 0;
            if (shown_in_ui(kHiddenFromUi.near_camera_rule)) {
                ImGui::BeginDisabled(why_character != nullptr);
                if (ImGui::Checkbox("Keep near-camera motion still (weapon animations, hands)", &near_rule)) {
                    s.near_camera_rule = near_rule;
                    reshade::set_config_value(nullptr, "FrameWarp", "NearCameraRule", near_rule ? "1" : "0");
                }
                ImGui::EndDisabled();
                hint("Turn off if the floor near the camera is kept still while strafing.", why_character);
            }
            bool share = s.follow_share != 0;
            if (shown_in_ui(kHiddenFromUi.follow_share)) {
                ImGui::BeginDisabled(why_character != nullptr);
                if (ImGui::Checkbox("Character/weapon by how much it follows the turn (new)", &share)) s.follow_share = share;
                ImGui::EndDisabled();
                hint("Each spot is moved by the share of the camera's turn it has followed on screen lately (the character the camera "
                     "orbits or follows: none; the scenery: all of it; the ground around the character: part of it) instead of being "
                     "held or not. No edge for it to split along, and much lighter. The stretch and holding the whole character are "
                     "not used with it. Remembered per game.", why_character);
            }
            if (shown_in_ui(kHiddenFromUi.share_from_input)) {
                const char* const why = first({why_character, !share ? "\"Character/weapon by how much it follows the turn\" is off" : nullptr});
                bool from_input = s.share_from_input != 0;
                ImGui::BeginDisabled(why != nullptr);
                if (ImGui::Checkbox("  ...measured against the turn from your input", &from_input)) s.share_from_input = from_input;
                ImGui::EndDisabled();
                hint("Measured against the part of the camera's turn your mouse or stick explains - what the warp applies - instead "
                     "of the camera's whole turn: a car's steering or a gun's own animation no longer counts. A spot whose motion "
                     "suddenly disagrees with what it has followed so far counts less. Remembered per game.", why);
            }
            int stretch = static_cast<int>(std::min(s.stretch_width, 32u));
            if (shown_in_ui(kHiddenFromUi.stretch)) {
                const char* const why = first({why_character, why_engine, why_shared});
                ImGui::BeginDisabled(why != nullptr);
                if (ImGui::SliderInt("Stretch around character/weapon (render px, XPAR engine)", &stretch, 0, 32, stretch ? "%d" : "off")) {
                    s.stretch_width = static_cast<std::uint32_t>(stretch);
                    const std::string value = std::to_string(stretch);
                    reshade::set_config_value(nullptr, "FrameWarp", "StretchWidth", value.c_str());
                }
                ImGui::EndDisabled();
                hint("The scenery beside it stretches instead of tearing into streaks when strafing or turning.", why);
            }
            bool orbited = s.turn_rule != 0;
            if (shown_in_ui(kHiddenFromUi.turn_rule)) {
                ImGui::BeginDisabled(why_character != nullptr);
                if (ImGui::Checkbox("Keep still what the camera turns around (third-person)", &orbited)) {
                    s.turn_rule = orbited;
                    reshade::set_config_value(nullptr, "FrameWarp", "HoldOrbitedCharacter", orbited ? "1" : "0");
                }
                ImGui::EndDisabled();
                hint("For over-the-shoulder cameras that circle the character: what barely moves on screen while turning is held.", why_character);
            }
            bool whole = s.hold_characters != 0;
            if (shown_in_ui(kHiddenFromUi.hold_whole_character)) {
                const char* const why = first({why_character, why_shared});
                ImGui::BeginDisabled(why != nullptr);
                if (ImGui::Checkbox("Hold the whole character", &whole)) s.hold_characters = whole;
                ImGui::EndDisabled();
                hint("A character the camera follows - running, its limbs swinging, the camera lagging a little - is held as one: "
                     "what stays in place on screen over several frames while the camera moves, and its moving parts touching it. "
                     "Grass, walls and floor it passes are not (they slide by). Objects followed by turning the camera are not held. "
                     "Remembered per game.", why);
            }
            bool reticles = s.hold_reticles != 0;
            if (shown_in_ui(kHiddenFromUi.hold_reticles)) {
                const char* const why = first({why_character, why_engine,
                                               alive && p.memory_guard >= 1 ? "video memory is short - the memory guard let the layers go" : nullptr});
                ImGui::BeginDisabled(why != nullptr);
                if (ImGui::Checkbox("Hold sight reticles", &reticles)) s.hold_reticles = reticles;
                ImGui::EndDisabled();
                hint("For red dot and holographic sights whose reticle skips while turning: the game draws it without depth of its own, "
                     "so it is warped with the scenery behind the glass. Here what is on the glass (reticle, glow, reflections) is "
                     "learned as a layer that moves with the gun, within a few frames of turning, and the warp moves only the scenery "
                     "under it. Sights the game draws with depth are held already. XPAR engine. Remembered per game.", why);
            }
        }
        {
            // Where the HUD is taken from, as one choice (2026-11-25, user: in the simplified panel too). It sets the three switches
            // listed below with ShowAllSettings=1 - KeepHudStill (use_ui_tags), GameHudLayers, HudLearn - each remembered per
            // game as before; a mix none of the choices makes shows as "Custom" and is left alone until one is picked.
            static const char* const kHudFrom[] = {"Automatic (default)", "The game's own HUD layer", "Learned HUD point", "Detected",
                                                   "Custom (set below)"};
            struct HudFrom { bool tags, layers, learn; };
            static constexpr HudFrom kHudFromFlags[] = {{true, true, true}, {true, true, false}, {false, false, true}, {false, false, false}};
            int hud_from = 4;
            for (int i = 0; i < 4; ++i)
                if (kHudFromFlags[i].tags == (s.use_ui_tags != 0) && kHudFromFlags[i].layers == (s.game_hud_layers != 0) &&
                    kHudFromFlags[i].learn == (s.hud_learn != 0))
                    hud_from = i;
            if (ImGui::Combo("Take the HUD from", &hud_from, kHudFrom, hud_from == 4 ? 5 : 4) && hud_from < 4) {
                s.use_ui_tags = kHudFromFlags[hud_from].tags;
                s.game_hud_layers = kHudFromFlags[hud_from].layers;
                s.hud_learn = kHudFromFlags[hud_from].learn;
            }
            hint("Automatic: the game's own HUD layer or HUD-less picture where it has one, else the point where the game draws its "
                 "HUD (learned), else the HUD is detected. The game's own HUD layer: only that, else detected - for a game where the "
                 "learned point takes something that is not the HUD. Learned HUD point: only the learned point, else detected - for a "
                 "game where the wrong layer is taken. Detected: always detected (\"Find the HUD\"). Remembered per game.");
            static const char* const kHudFind[] = {"Learned from camera motion", "From the upscaler output (DLSS or FSR)",
                                                   "Upscaler output + camera motion check (default)"};
            int find = s.hud_from_scene > 2 ? 2 : int(s.hud_from_scene);
            if (shown_in_ui(kHiddenFromUi.find_hud) || hud_from == 3) {
                ImGui::BeginDisabled(why_hud != nullptr);
                if (ImGui::Combo("Find the HUD", &find, kHudFind, 3)) {
                    s.hud_from_scene = find;
                    static const char* const kValues[] = {"0", "1", "2"};
                    reshade::set_config_value(nullptr, "FrameWarp", "HudFromDlssOutput", kValues[find]);
                }
                ImGui::EndDisabled();
                hint(find == 0 ? "Learns what stays put while the camera moves; the only choice without an upscaler output."
                     : find == 1 ? "Sharper and instant, but in some games it may keep parts of the scenery still; check with the mask view."
                                 : "From the upscaler output, minus what is seen moving with the world when the camera turns; check with the mask view.",
                     why_hud);
            }
            // (the game's HUD layer and HUD learning are the add-on's: what they give is used with the HUD kept still or not -
            // the HUD-less picture is warped and the HUD laid over it (own_warp's split) - so never greyed)
            bool layers = s.game_hud_layers != 0;
            if (shown_in_ui(kHiddenFromUi.game_hud_layers) && ImGui::Checkbox("Use the game's own HUD layer when found", &layers)) s.game_hud_layers = layers;
            if (shown_in_ui(kHiddenFromUi.game_hud_layers))
                hint("Where the game draws its HUD into a layer of its own, or onto its final picture after a step XPAR can catch, the HUD "
                     "is taken from there: exact, nothing to detect. Off: the HUD is always detected (as chosen above) - for a game "
                     "where the wrong layer is taken. Direct3D 12 games. Remembered per game.");
            bool learn = s.hud_learn != 0;
            if (shown_in_ui(kHiddenFromUi.hud_learn) && ImGui::Checkbox("Learn where the game draws its HUD (where nothing above gives it)", &learn)) s.hud_learn = learn;
            if (s.hud_learn && g_producer && g_producer->shared()) {
                const auto& lh = g_producer->shared()->hooks;
                if (g_producer->game_gives_hud())  // (see hud_learn::on_present: nothing tried or copied meanwhile)
                    ImGui::TextDisabled("HUD learning: paused - the game gives its HUD itself%s", lh.learn_locked ? " (a learned point kept)" : "");
                else if (g_producer->generation_active())
                    ImGui::TextDisabled("HUD learning: paused - not possible with the game's frame generation on%s", lh.learn_locked ? " (a learned point kept)" : "");
                else if (lh.learn_locked)
                    ImGui::TextDisabled("HUD learning: learned (%08x), the HUD taken from there on %u frames", lh.learn_locked, lh.learn_used);
                else
                    ImGui::TextDisabled("HUD learning: learning - %u candidates, trying %08x, %u copies taken", lh.learn_candidates, lh.learn_active,
                                        lh.learn_probes);
                ImGui::SameLine();
                if (ImGui::SmallButton("Relearn")) ++s.hud_relearn;
            } else if (fw::hud_learn::saved_point()) {
                // (learning off: nothing learned is in use, the saved point waits for learning to be on again - Relearn forgets it)
                ImGui::TextDisabled("HUD learning: off - a learned point is saved for when it is on");
                ImGui::SameLine();
                if (ImGui::SmallButton("Relearn")) fw::hud_learn::forget_saved();
                hint("Forgets the saved point: the HUD point is learned again once HUD learning is on.");
            }
            // Where the HUD comes from right now, and the game's own HUD layer if XPAR found one.
            if (hud_kept && g_producer && g_producer->shared()) {
                const auto& ps = g_producer->shared()->presenter;
                const auto& hs = g_producer->shared()->hooks;
                static const char* const kSources[] = {"-", "the game's HUD layers (HUD-less picture + UI layer)", "the game's HUD-less picture",
                                                       "the game's own HUD layer (exact)", "the upscaler output", "the upscaler output + camera motion check",
                                                       "learned from camera motion", "the game's HUD point (learned)"};
                if (ps.hud_source > 0 && ps.hud_source < 8) ImGui::TextDisabled("HUD in use: from %s", kSources[ps.hud_source]);
                if (!s.game_hud_layers)
                    ImGui::TextDisabled("Game's HUD layer: not used (the HUD is detected)");
                // (a game may use both: Hi-Fi Rush has a layer in its splash screens, draws its HUD straight onto the
                // picture in game - each shown)
                if (s.game_hud_layers && hs.ui_layer_w && ps.layer_trust == 2)
                    ImGui::TextDisabled("Game's HUD layer: a layer was found, but it is not drawn over the finished picture - not a HUD: the HUD is detected");
                else if (s.game_hud_layers && hs.ui_layer_w)
                    ImGui::TextDisabled("Game's HUD layer: found (%ux%u, format %u), taken on %u frames, %u handed over%s%s", hs.ui_layer_w, hs.ui_layer_h,
                                        hs.ui_layer_format, hs.ui_layer_taken, hs.ui_layer_handed,
                                        ps.layer_trust == 1 ? " - checked: it is the HUD" : " - being checked",
                                        hs.ui_layer_pass == 2 ? " - its pass failed" : "");
                if (s.game_hud_layers && hs.hudless_copies)
                    ImGui::TextDisabled("Game's HUD drawn straight into its picture: HUD-less copies taken on %u frames, %u handed over%s",
                                        hs.hudless_copies, hs.hudless_handed, ps.hud_source == 2 ? " - in use" : "");
                if (!s.game_hud_layers || hs.ui_layer_w || hs.hudless_copies) {
                } else if (ps.hud_source == 1 || ps.hud_source == 2)
                    ImGui::TextDisabled("Game's HUD layer: not needed (the game hands its HUD over itself)");
                else
                    ImGui::TextDisabled("Game's HUD layer: not found (the HUD is detected)");
            }
            if (shown_in_ui(kHiddenFromUi.fill_behind_hud)) {
                // (main.cpp: the fill only from the upscaler's output - Find the HUD 1 or 2 - and the XPAR engine; own_warp: not
                // with the game's HUD layers, whose HUD-less picture has the scenery itself)
                const char* const why = first({why_hud, why_engine, find == 0 ? "\"Find the HUD\" learns from camera motion - no upscaler output to fill from" : nullptr});
                bool fill = s.hud_fill != 0;
                ImGui::BeginDisabled(why != nullptr);
                if (ImGui::Checkbox("Fill behind the HUD from the upscaler output (XPAR engine)", &fill)) {
                    s.hud_fill = fill;
                    reshade::set_config_value(nullptr, "FrameWarp", "FillBehindHud", fill ? "1" : "0");
                }
                ImGui::EndDisabled();
                hint("Shows the scenery the HUD covers when the camera turns, instead of a smeared trail.", why);
            }
        }
        if (shown_in_ui(kHiddenFromUi.force_borderless)) {
            bool borderless = force_borderless();
            if (ImGui::Checkbox("Force a borderless window (for games that only run in exclusive fullscreen)", &borderless))
                reshade::set_config_value(nullptr, "FrameWarp", "ForceBorderless", borderless ? "1" : "0");
            hint("XPAR can't show over exclusive fullscreen; applies when the game is restarted; remembered for this game.");
        }
    }

    if (ImGui::CollapsingHeader("Debug")) {
        bool strip = s.overlay_debug != 0;
        if (ImGui::Checkbox("Debug strip (top-left, shows every presented frame)", &strip)) s.overlay_debug = strip;
        bool invert = s.invert_warp != 0;
        if (shown_in_ui(kHiddenFromUi.invert_warp) && ImGui::Checkbox("Invert warp (debug)", &invert)) s.invert_warp = invert;
        if (s.no_warp_mask || s.keep_attached) {
            bool show = s.show_mask != 0;
            if (ImGui::Checkbox("Show the mask (debug: magenta = kept still; learned HUD: green = being learned)", &show)) s.show_mask = show;
        }
        bool record = s.record_diagnostics != 0;
        if (ImGui::Checkbox("Record detailed diagnostics (for troubleshooting)", &record)) {
            s.record_diagnostics = record;
            reshade::set_config_value(nullptr, "FrameWarp", "RecordDiagnostics", record ? "1" : "0");
        }
        hint("Frame-by-frame recordings in the FrameWarp\\logs folder; remembered for this game.");
    }

    // Feature test (development, ShowAllSettings=1 only - Settings::dev_features_off): each category of work switched off by what
    // it does in the picture, over the settings above (which keep their values); never saved - all on at each launch. The
    // presenter's log writes the GPU lines of the time before each change (detailed diagnostics on), then the new state.
    if (shown_in_ui(true) && ImGui::CollapsingHeader("Feature test (development)")) {
        struct Category { std::uint32_t bit; const char* name; const char* what; };
        static const Category categories[] = {
            {fw::kDevCarried, "Weapon / character carried with the camera",
             "Off: the first-person weapon and a third-person character are warped as scenery (follow share, attached pixels, "
             "whole-character hold and sight reticles off)."},
            {fw::kDevTether, "No tears between near and far (continuous warp)",
             "Off: no displacement field - the old holding way, gaps beside what is held filled from elsewhere."},
            {fw::kDevHud, "HUD kept still",
             "Off: the HUD is warped with the picture (the game's HUD layers, HUD detection and learning off - in the add-on too)."},
            {fw::kDevMemory, "Uncovered areas from the scenery seen before (background memory)",
             "Off: what a turn uncovers is filled without the memory."},
            {fw::kDevBetween, "Movement between game frames (two frames blended, the weapon's own motion)",
             "Off: what moves on its own stays where the game frame shows it until the next one."},
            {fw::kDevEdges, "Dithered screen edges",
             "Off: past the frame's edge its edge pixels are extended."},
            {fw::kDevLimits, "Passes limited to where they matter (same picture)",
             "On: the blend's halo passes skip what has nothing moving within reach, the mask what has nothing carried or "
             "attached around it, the continuous warp's field what has no tear between near and far within reach - the "
             "same picture (but for a few pixels at the screen's edge). Off: every pass over the whole picture, as before."},
            {fw::kDevProgressive, "Progressive work (2026-11-20)",
             "On: the warp's field solved on coarser blocks while the view is still or slow (dev key FieldBlocksBySpeed, on; =0 off), "
             "the learned HUD detection looking closely only where HUD was found, the field's untorn blocks skipped, the search "
             "pass also with a sight's reticle layer, the own motion estimate lighter (dev key FlowLight=1 only - off by default: "
             "it moved edges where the game gives no vectors). Off: each as before - to compare GPU time and picture."},
            {fw::kDevFewerSubmits, "Fewer interruptions of the game (2026-11-21)",
             "On: a refresh with nothing new to show sends nothing to the GPU, and a game frame's analysis and HUD/mask/memory "
             "go to the GPU together - each piece of work sent stops the game's own for a moment. Off: as before - to compare "
             "the game's fps. The picture is the same."},
            {fw::kDevBlendNear, "Blend the frame before only near movers (2026-11-25)",
             "On: XPAR frame generation mixes in the frame before only where something moves on its own within reach - not on "
             "scenery whose vectors differ a little from the camera's. Needs \"Passes limited to where they matter\" on. Off: "
             "blended wherever the vectors differ from the camera's, as before."},
            {fw::kDevTetherDither, "Continuous warp: no stretch (gaps filled, 2026-11-29)",
             "On: the continuous warp still decides what holds, but nothing is shown stretched or pulled - the scenery the field "
             "dragged is shown where its own motion lands it, and the gaps that leaves beside the weapon, a character or anything "
             "nearer are filled from behind, steady across game frames. Off: the scenery beside them stretched, as before."},
        };
        ImGui::TextUnformatted("Unticked = switched off now (not saved). Each change is logged with the GPU time before it.");
        for (const auto& c : categories) {
            bool on = !fw::dev_off(s, c.bit);
            if (ImGui::Checkbox(c.name, &on)) s.dev_features_off = on ? (s.dev_features_off & ~c.bit) : (s.dev_features_off | c.bit);
            hint(c.what);
        }
        // (the no-stretch picks - shipped 2026-11-29 as a category above, its fill and outline still to compare)
        {
            // (its picks - dev/PLAN_fill_visibility.md: dev_features_off bits 16-21, 0 = the default / the env's)
            static const char* const fills[] = {"Default (7, or FW_TETHER_FILL)", "0: the frame as it is", "A: memory, else stretched far",
                                                "B: memory, else far edge / stretched", "C: as B, pattern with the scenery",
                                                "4: steady (the refresh before's fill, carried)", "5: push-pull from behind",
                                                "6: steady, else push-pull", "7: steady across game frames", "8: ghosting (what moves, stretched)"};
            static const int fill_bits[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
            int fi = int((s.dev_features_off >> fw::kDevFillShift) & 15u);
            if (fi > 9) fi = 0;
            ImGui::SetNextItemWidth(320);
            if (ImGui::Combo("Gap fill (test)", &fi, fills, 10))
                s.dev_features_off = (s.dev_features_off & ~(15u << fw::kDevFillShift)) | (std::uint32_t(fill_bits[fi]) << fw::kDevFillShift);
            hint("What the no-stretch test shows in a gap no frame has. A-C and 4-6 take the background memory first; 4 keeps the "
                 "refresh before's fill of the same spot of the far scenery (steadier between game frames); 5 a smooth fill from the "
                 "far side's colours (push-pull); 6 the steady fill, else push-pull; 7 as 4, kept across game frames too (up to three); 8 ghosting: what moves stretched into the gap, no memory.");
            static const char* const outlines[] = {"Default (1 px movers only, or FW_TETHER_OUTLINE)", "2 rendered px", "1 rendered px", "None",
                                                   "1 rendered px, movers only"};
            int oi = int((s.dev_features_off >> fw::kDevOutlineShift) & 7u);
            if (oi > 4) oi = 0;
            ImGui::SetNextItemWidth(320);
            if (ImGui::Combo("Outline kept (test)", &oi, outlines, 5))
                s.dev_features_off = (s.dev_features_off & ~(7u << fw::kDevOutlineShift)) | (std::uint32_t(oi) << fw::kDevOutlineShift);
            hint("How close to a nearer thing's edge the no-stretch test keeps the field's placing (its anti-aliased outline goes "
                 "with it): wider stops more specks of it floating off, but shows as a ring of background around it. Movers only: a nearer thing "
                 "that moves with what is beside it (the far ground against the sky at the horizon) has no outline kept.");
        }
        if (ImGui::Button("All as shipped")) s.dev_features_off = 0;
    }

    if (ImGui::CollapsingHeader("FSR diagnostics (AMD FidelityFX 2 / 3.0 / 3.1 / 4)")) {
        const auto& f = sh.fsr;
        ImGui::Text("Hooks: amd_fidelityfx_dx12 %s, loader %s, upscaler %s", (f.hooks & 3) ? "yes" : "no", (f.hooks & 12) ? "yes" : "no",
                    (f.hooks & 48) ? "yes" : "no");
        ImGui::Text("Hooks: FSR 3.0 (ffx_fsr3upscaler_x64) %s, FSR 2 (ffx_fsr2_api_x64) %s", (f.hooks & 192) ? "yes" : "no",
                    (f.hooks & 768) ? "yes" : "no");
        ImGui::Text("Calls: upscale contexts %u, upscale dispatches %u, resets %u", f.upscale_creates, f.upscale_dispatches, f.resets);
        ImGui::Text("Render %ux%u -> output %ux%u, context flags 0x%X%s", f.render_w, f.render_h, f.out_w, f.out_h, f.create_flags,
                    (f.create_flags & 8) ? " (depth inverted)" : "");
        ImGui::Text("Depth fmt %u state 0x%X | motion fmt %u | output state 0x%X", f.depth_format, f.depth_state, f.mv_format, f.output_state);
        ImGui::Text("Camera: near %.3g far %.3g, vertical FOV %.1f deg | jitter %.3f, %.3f | MV scale %g, %g", f.near_plane, f.far_plane,
                    f.fov * 57.29578f, f.jitter[0], f.jitter[1], f.mv_scale[0], f.mv_scale[1]);
        ImGui::Text("Frames published from FSR (camera estimated): %u | outputs copied for HUD detection: %u", f.frames_published, f.outputs_copied);
    }
    if (ImGui::CollapsingHeader("NGX diagnostics (DLSS without Streamline)")) {
        const auto& n = sh.ngx;
        ImGui::Text("Hooks: D3D12 CreateFeature %s, EvaluateFeature %s | Vulkan CreateFeature %s, EvaluateFeature %s",
                    (n.hooks & 1) ? "yes" : "no", (n.hooks & 2) ? "yes" : "no", (n.hooks & 12) ? "yes" : "no", (n.hooks & 16) ? "yes" : "no");
        ImGui::Text("Calls: create %u (DLSS %u), evaluate %u (DLSS %u, unknown handle %u), resets %u", n.create_calls, n.dlss_creates,
                    n.evaluate_calls, n.dlss_calls, n.unknown_handle_calls, n.resets);
        for (int i = 0; i < 16; ++i)
            if (n.feature_calls[i]) ImGui::Text("  feature %2d: %u evaluations", i, n.feature_calls[i]);
        if (n.identified_by_inputs) ImGui::TextDisabled("  DLSS recognised from its inputs (it was created before the hooks)");
        if (n.frames_published) ImGui::Text("  frames published from DLSS (camera estimated): %u", n.frames_published);
        if (n.frames_joined) ImGui::Text("  depth and motion vectors taken at the DLSS call (the game's camera): %u", n.frames_joined);
        ImGui::Text("DLSS (%s) create: render %ux%u -> output %ux%u, flags 0x%X (%s%s%s%s)",
                    n.dlss_feature == 13 ? "Ray Reconstruction" : n.dlss_feature == 1 ? "Super Resolution" : "none yet", n.render_w, n.render_h, n.out_w, n.out_h,
                    n.create_flags, (n.create_flags & 1) ? "HDR " : "", (n.create_flags & 2) ? "MV-low-res " : "",
                    (n.create_flags & 4) ? "MV-jittered " : "", (n.create_flags & 8) ? "depth-inverted" : "");
        ImGui::Text("  depth %ux%u fmt %u | motion %ux%u fmt %u", n.depth_w, n.depth_h, n.depth_format, n.mv_w, n.mv_h, n.mv_format);
        ImGui::Text("  colour %ux%u fmt %u | output %ux%u fmt %u", n.color_w, n.color_h, n.color_format, n.output_w, n.output_h,
                    n.output_format);
        ImGui::Text("  render subrect %ux%u | jitter %.3f, %.3f | MV scale %.4g, %.4g", n.subrect_w, n.subrect_h, n.jitter[0], n.jitter[1],
                    n.mv_scale[0], n.mv_scale[1]);
    }
    if (ImGui::CollapsingHeader("Streamline diagnostics")) {
        ImGui::Text("Hooks: constants %s, tag %s, tagForFrame %s, PCL %s",
                    (h.hooks_installed & 1) ? "yes" : "NO", (h.hooks_installed & 2) ? "yes" : "NO",
                    (h.hooks_installed & 4) ? "yes" : "NO", (h.hooks_installed & 8) ? "yes" : "no");
        ImGui::Text("Calls: constants %u, tag %u, tagForFrame %u, markers %u", h.constants_calls, h.tag_calls,
                    h.tag_for_frame_calls, h.marker_calls);
        ImGui::Text("Layout base: constants %d, tags %d (stride %u) | published %u, dropped %u, copy failures %u",
                    h.constants_base, h.tag_base, h.pad, h.frames_published, h.slots_dropped, h.copies_failed);
        ImGui::Text("Markers: sim %u/%u submit %u/%u present %u/%u", h.marker_counts[0], h.marker_counts[1],
                    h.marker_counts[2], h.marker_counts[3], h.marker_counts[4], h.marker_counts[5]);
        for (int t = 0; t < 64; ++t) {
            if (!h.tag_count[t]) continue;
            const char* f = format_name(h.tag_format[t]);
            if (f) ImGui::Text("  tag type %2d: %ux%u %s (%u)", t, h.tag_width[t], h.tag_height[t], f, h.tag_count[t]);
            else ImGui::Text("  tag type %2d: %ux%u fmt %u (%u)", t, h.tag_width[t], h.tag_height[t], h.tag_format[t], h.tag_count[t]);
        }
        std::string exports = "Other exports:";
        for (int i = 0; i < fw::kCountedExportCount; ++i)
            exports += " " + std::string(fw::kCountedExports[i] + 2) + "=" + std::to_string(h.export_calls[i]);
        ImGui::TextWrapped("%s", exports.c_str());
        std::string features = "slIsFeatureLoaded (id:result/loaded):";
        for (int i = 0; i < fw::kProbedFeatureCount; ++i)
            features += " " + std::to_string(fw::kProbedFeatures[i]) + ":" + std::to_string(h.feature_result[i]) + "/" + std::to_string(h.feature_loaded[i]);
        ImGui::TextWrapped("%s", features.c_str());
        ImGui::Text("Marker lookup: PCL %d, Reflex %d", h.pcl_lookup_result, h.reflex_lookup_result);
        ImGui::TextUnformatted("UE plugin probes (calls):");
        for (int i = 0; i < fw::kProbeCount; ++i)
            ImGui::Text("  %-28s %s %u", fw::kProbes[i].name, (h.probe_installed & (1u << i)) ? "hooked" : "not hooked", h.probe_calls[i]);
        if (h.message[0]) ImGui::TextWrapped("Last message: %s", h.message);
        if (!fw::streamline_loaded()) ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "sl.interposer.dll is not loaded in this game.");
        else if (!h.tag_calls && !h.tag_for_frame_calls)
            ImGui::TextWrapped("No Streamline tags yet. Add r.Streamline.ForceTagging=1 under [ConsoleVariables] in Engine.ini.");
    }
}

void register_callbacks() {
    reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
    reshade::register_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);
    reshade::register_event<reshade::addon_event::reshade_present>(on_reshade_present);
    reshade::register_event<reshade::addon_event::reshade_finish_effects>(fw::on_reshade_finish_effects);
    reshade::register_event<reshade::addon_event::reshade_reloaded_effects>(fw::on_reshade_reloaded_effects);
    fw::output_effects::register_events();
    fw::register_depth_choice_events();
    fw::register_stencil_dump_events();
    fw::ui_probe::init();
    fw::mv_probe::init();
    fw::camera_search::init();
    fw::shader_scan::init();
    fw::hud_learn::init(
        [](std::uint64_t picture, bool d3d11, std::uint32_t state, std::uint64_t list, std::uint32_t candidate, bool end, bool use) {
            if (!g_producer || !g_producer->shared() || !fw::hud_learn_on(g_producer->shared()->settings)) return;
            if (d3d11) g_producer->on_hud_probe_d3d11(reinterpret_cast<ID3D11Resource*>(picture), reinterpret_cast<ID3D11DeviceContext*>(list), candidate, use);
            else g_producer->on_hud_probe(reinterpret_cast<ID3D12Resource*>(picture), static_cast<D3D12_RESOURCE_STATES>(state),
                                          reinterpret_cast<ID3D12GraphicsCommandList*>(list), candidate, end, use);
        },
        [] { if (g_producer && g_producer->shared() && fw::hud_learn_on(g_producer->shared()->settings)) g_producer->on_hud_none(); });
    fw::ui_layer::init(
        [](std::uint64_t layer, std::uint32_t state, std::uint64_t list, bool inverted) {
            if (g_producer && g_producer->shared() && fw::hud_layers_on(g_producer->shared()->settings))
                g_producer->on_ui_layer(reinterpret_cast<ID3D12Resource*>(layer), static_cast<D3D12_RESOURCE_STATES>(state),
                                        reinterpret_cast<ID3D12GraphicsCommandList*>(list), inverted);
        },
        [](std::uint64_t picture, std::uint32_t state, std::uint64_t list) {
            if (g_producer && g_producer->shared() && fw::hud_layers_on(g_producer->shared()->settings))
                g_producer->on_hudless_copy(reinterpret_cast<ID3D12Resource*>(picture), static_cast<D3D12_RESOURCE_STATES>(state),
                                            reinterpret_cast<ID3D12GraphicsCommandList*>(list));
        },
        [](std::uint64_t image, std::uint32_t format, std::uint32_t width, std::uint32_t height, std::uint32_t state, std::uint64_t cb) {
            if (!g_producer || !g_producer->shared() || !fw::hud_layers_on(g_producer->shared()->settings)) return;
            // (the layer's state as the D3D12 one it maps to - back to the Vulkan layout it is in: VkImageLayout values)
            std::uint32_t layout = 1;  // GENERAL
            if (state & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) layout = 1;
            else if (state & (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
                layout = 5;  // SHADER_READ_ONLY_OPTIMAL
            else if (state & D3D12_RESOURCE_STATE_RENDER_TARGET) layout = 2;  // COLOR_ATTACHMENT_OPTIMAL
            else if (state & D3D12_RESOURCE_STATE_COPY_SOURCE) layout = 6;  // TRANSFER_SRC_OPTIMAL
            else if (state & D3D12_RESOURCE_STATE_COPY_DEST) layout = 7;  // TRANSFER_DST_OPTIMAL
            g_producer->on_ui_layer_vk(image, static_cast<DXGI_FORMAT>(format), width, height, layout,
                                       reinterpret_cast<void*>(cb));
        },
        [](std::uint64_t picture, std::uint32_t kind, std::uint64_t context) {
            if (g_producer && g_producer->shared() && fw::hud_layers_on(g_producer->shared()->settings))
                g_producer->on_hud_before_d3d11(reinterpret_cast<ID3D11Resource*>(picture), kind, reinterpret_cast<ID3D11DeviceContext*>(context));
        },
        [](std::uint64_t image, std::uint32_t format, std::uint32_t width, std::uint32_t height, std::uint32_t layout, std::uint64_t cb) {
            if (g_producer && g_producer->shared() && fw::hud_layers_on(g_producer->shared()->settings))
                g_producer->on_hudless_vk(image, static_cast<DXGI_FORMAT>(format), width, height, layout, reinterpret_cast<void*>(cb));
        });
    reshade::register_event<reshade::addon_event::finish_present>(on_finish_present);
    reshade::register_event<reshade::addon_event::present>(on_present);
    reshade::register_event<reshade::addon_event::execute_command_list>(on_execute_command_list);
    reshade::register_event<reshade::addon_event::barrier>(on_tag_barrier);
    reshade::register_event<reshade::addon_event::copy_texture_region>(on_tag_copy_region);
    reshade::register_event<reshade::addon_event::copy_resource>(on_tag_copy);
    reshade::register_event<reshade::addon_event::create_resource>(on_create_resource);
    reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
    reshade::register_event<reshade::addon_event::reshade_open_overlay>(on_open_overlay);
    reshade::register_event<reshade::addon_event::create_swapchain>(on_create_swapchain);
    reshade::register_event<reshade::addon_event::set_fullscreen_state>(on_set_fullscreen_state);
    reshade::register_overlay("XPAR", draw_overlay);
}
void unregister_callbacks() {
    reshade::unregister_overlay("XPAR", draw_overlay);
    reshade::unregister_event<reshade::addon_event::set_fullscreen_state>(on_set_fullscreen_state);
    reshade::unregister_event<reshade::addon_event::create_swapchain>(on_create_swapchain);
    reshade::unregister_event<reshade::addon_event::reshade_open_overlay>(on_open_overlay);
    reshade::unregister_event<reshade::addon_event::destroy_device>(on_destroy_device);
    reshade::unregister_event<reshade::addon_event::create_resource>(on_create_resource);
    reshade::unregister_event<reshade::addon_event::present>(on_present);
    reshade::unregister_event<reshade::addon_event::execute_command_list>(on_execute_command_list);
    reshade::unregister_event<reshade::addon_event::barrier>(on_tag_barrier);
    reshade::unregister_event<reshade::addon_event::copy_texture_region>(on_tag_copy_region);
    reshade::unregister_event<reshade::addon_event::copy_resource>(on_tag_copy);
    reshade::unregister_event<reshade::addon_event::finish_present>(on_finish_present);
    fw::frame_cap_shutdown();
    fw::unregister_depth_choice_events();
    fw::unregister_stencil_dump_events();
    fw::camera_search::shutdown();
    fw::mv_probe::shutdown();
    fw::ui_probe::shutdown();
    fw::ui_layer::shutdown();
    fw::shader_scan::shutdown();
    fw::hud_learn::shutdown();
    fw::output_effects::unregister_events();
    reshade::unregister_event<reshade::addon_event::reshade_reloaded_effects>(fw::on_reshade_reloaded_effects);
    reshade::unregister_event<reshade::addon_event::reshade_finish_effects>(fw::on_reshade_finish_effects);
    reshade::unregister_event<reshade::addon_event::reshade_present>(on_reshade_present);
    reshade::unregister_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);
    reshade::unregister_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
}
}  // namespace

extern "C" {
__declspec(dllexport) const char* NAME = "XPAR";
__declspec(dllexport) const char* DESCRIPTION = "xPoiler's Asynchronous Reprojection: camera reprojection at the display's refresh rate, fed by DLSS or FSR data.";

__declspec(dllexport) bool AddonInit(HMODULE addon_module, HMODULE reshade_module) noexcept {
    if (!reshade::register_addon(addon_module, reshade_module)) {
        // ReShade does not always log why it refused: note what we can see in
        // %LOCALAPPDATA%\FrameWarp\addon-init.log so a failure to load can be diagnosed.
        wchar_t local[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) {
            const std::wstring dir = std::wstring(local) + L"\\FrameWarp";
            CreateDirectoryW(dir.c_str(), nullptr);
            FILE* f = nullptr;
            if (_wfopen_s(&f, (dir + L"\\addon-init.log").c_str(), L"a") == 0 && f) {
                wchar_t exe[MAX_PATH]{}, rs[MAX_PATH]{};
                GetModuleFileNameW(nullptr, exe, MAX_PATH);
                if (reshade_module) GetModuleFileNameW(reshade_module, rs, MAX_PATH);
                const auto reg = reshade_module ? GetProcAddress(reshade_module, "ReShadeRegisterAddon") : nullptr;
                using ImGuiTableFn = const void* (*)(std::uint32_t);
                const auto imgui = reshade_module ? reinterpret_cast<ImGuiTableFn>(GetProcAddress(reshade_module, "ReShadeGetImGuiFunctionTable")) : nullptr;
                std::fprintf(f, "FrameWarp " FW_VERSION " could not register with ReShade in %ls\n", exe);
                std::fprintf(f, "  ReShade module %p (%ls): ReShadeRegisterAddon %p, ImGui table for version %d: %p\n",
                             static_cast<void*>(reshade_module), rs, reinterpret_cast<void*>(reg), IMGUI_VERSION_NUM,
                             imgui ? imgui(IMGUI_VERSION_NUM) : nullptr);
                std::fclose(f);
            }
        }
        return false;
    }
    g_module = addon_module;
    // Inline hooks jump into this module; keep it loaded for the life of the process even when
    // ReShade unloads add-ons between device recreations.
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&AddonInit), &pinned);
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(addon_module, path, MAX_PATH);
    std::wstring dir = path;
    dir = dir.substr(0, dir.find_last_of(L"\\/"));
    g_presenter_path = dir + L"\\FrameWarp\\FrameWarpPresenter.exe";
    fw::install_fault_log(dir + L"\\FrameWarp\\logs");  // (faults recorded - see fault_log.cpp)
    CreateDirectoryW((dir + L"\\FrameWarp\\profiles").c_str(), nullptr);
    fw::hud_learn::set_profile(dir + L"\\FrameWarp\\profiles\\hud_point.txt", addon_build());
    if (!g_producer) {
        g_producer = std::make_unique<fw::Producer>();
        g_producer->log_line = [](const char* text) { fw::diag_log(reshade::log::level::info, text); };
    }
    fw::install_streamline_hooks(g_producer.get());
    fw::install_ngx_hooks(g_producer.get());
    fw::install_ffx_hooks(g_producer.get());
    fw::install_game_probes(g_producer->shared() ? &g_producer->shared()->hooks : nullptr);
    dock_panel_by_default();
    register_callbacks();
    return true;
}

__declspec(dllexport) void AddonUninit(HMODULE addon_module, HMODULE reshade_module) noexcept {
    unregister_callbacks();
    // The producer (and hooks) stay alive: the module is pinned and hooks may still fire.
    reshade::unregister_addon(addon_module, reshade_module);
}
}
