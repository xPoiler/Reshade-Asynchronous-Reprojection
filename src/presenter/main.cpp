// FrameWarpPresenter: presents the game's latest frame at display rate, reprojected with NVIDIA
// Latewarp to the camera predicted from raw mouse input and the game's own camera history.
#include "presenter/pose.hpp"
#include "presenter/camera_estimator.hpp"
#include "presenter/motion_search.hpp"
#include "presenter/frame_clock.hpp"
#include "presenter/camera_search.hpp"
#include "presenter/renderer.hpp"
#include "presenter/output_effects.hpp"
#include "shared/camera_check.hpp"
#include "shared/test_bench.hpp"
#include <shellapi.h>
#include <compressapi.h>
#include <winternl.h>  // NTSTATUS for d3dkmthk.h
#include <d3dkmthk.h>
#include <dxgi1_4.h>
#include <pdh.h>
#include <Xinput.h>
#include <wrl/client.h>
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <mutex>
#include <deque>
#include <cstring>
#include <share.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

namespace fw {
namespace {
// (development, AlwaysWarp - FW_ALWAYS_WARP: see where it is read)
bool g_always_warp = false;

double g_qpc_to_seconds = 0;
std::int64_t g_qpc_frequency = 10000000;
char g_gpu_priority[32] = "normal";
double seconds(std::int64_t qpc) { return double(qpc) * g_qpc_to_seconds; }
double now_seconds() { return seconds(qpc_now()); }

struct App {
    DWORD pid = 0;
    // The presenter inside the game (Direct3D 12 games): FrameWarpPresenter.dll, started by the add-on with the game's
    // device - no process-wide changes (priority classes, DPI), and a lost device ends the presenter, not the game.
    // start_failed: the renderer did not start there - the add-on falls back to FrameWarpPresenter.exe
    ID3D12Device* device = nullptr;
    bool in_process = false;
    DWORD ui_thread = 0;
    std::atomic<bool> start_failed{false};
    // (development, a gate for an intake inside the game beside the exe's warp: FW_SHADOW_INTAKE=1, set by the add-on with ShadowIntake=1. Inside
    // the game beside FrameWarpPresenter.exe, taking in every game frame as Show original does and nothing else: no window,
    // no warp, no present, no claims - on a private copy of the shared memory, refreshed every refresh, so nothing it
    // writes reaches the add-on or the exe. What the game's fps loses to it is the intake's cost inside the game while the
    // exe's warp interrupts the game)
    bool shadow = false;
    // (the intake in the game, dev/PLAN_intake_in_game.md 2c - FW_GAME_INTAKE=1, set by the add-on: this presenter, inside the game,
    // takes the frames in on the game's own queue - handed over each present, fw_presenter_game_queue - and hands each finished set
    // to FrameWarpPresenter.exe through Shared::handoff; no window, no warp, no present. The exe warps only meanwhile)
    bool game_intake = false;
    std::atomic<ID3D12CommandQueue*> game_queue{nullptr};
    std::atomic<bool> game_pause{false};  // (development - dev/handoff_e2e: the game side held)
    // (IntakeAtPresent: the renderer whose kept intake the game's present sends - see Renderer::flush_at_present - and the
    // game's last present, for where in its frame the intake is sent)
    std::mutex present_mutex;
    Renderer* present_renderer = nullptr;
    std::atomic<std::int64_t> last_present_qpc{0};
    Shared* real_shared = nullptr;
    HANDLE game_process = nullptr;
    HANDLE mapping = nullptr;
    Shared* shared = nullptr;
    HWND overlay = nullptr;
    HWND game = nullptr;
    std::atomic<bool> running{true};
    std::atomic<bool> visible{false};     // game window in front and reprojection enabled
    std::atomic<bool> has_frames{false};  // presenter has something valid to show
    std::atomic<std::uint32_t> client_w{0}, client_h{0};
    // The refresh rate of the display the game is on, from its current mode (0: not known); read by the window
    // thread (see follow_game_window), used by the render thread's vblank clock.
    std::atomic<double> display_mode_hz{0.0};
    HMONITOR display_monitor = nullptr;
    double display_checked = 0;
    PoseModel model;
    std::filesystem::path base_dir, profile_path;
    std::filesystem::path data_dir;  // logs, calibration, captures: base_dir, or %LOCALAPPDATA%\FrameWarp\<game folder> when that is read-only
    FILE* log = nullptr;
    // Analysis logs (all times are raw QPC ticks, same clock in both processes).
    FILE* csv_events = nullptr;   // game-side timeline
    FILE* csv_mouse = nullptr;    // raw input
    FILE* csv_stick = nullptr;    // controller right stick (on change)
    FILE* csv_hooks = nullptr;    // the add-on's call counters (Streamline, NGX, FSR, frame generation), cumulative, once a second
    FILE* csv_upscaler = nullptr; // what the game hands its upscaler (DLSS / FSR inputs: sizes, formats, motion vector scale, jitter), once a second
    std::atomic<bool> controller{false};  // an XInput controller is connected and read
    FILE* csv_motion = nullptr;   // per game frame: agreement of the motion vectors with depth + camera
    FILE* csv_sources = nullptr;  // ingested frames + camera
    FILE* csv_outputs = nullptr;  // presented frames + applied warp
    FILE* csv_probe = nullptr;    // per probed game frame: HUD learning's numbers (hud_learn_rules.hpp; replayed by hud_learn_tests)
    FILE* csv_share = nullptr;    // per game frame: what the near-camera spots learn their follow share from (Renderer::ShareDiag)
    std::int64_t events_read = 0;
    bool mark_was_down = false, dump_was_down = false, record_was_down = false;
};
// (never destroyed, nor g_rec and g_files: inside the game - FrameWarpPresenter.dll - the process ends under the presenter's
// threads, and a std::thread still running when its owner is destroyed aborts the game on exit; the add-on keeps its
// producer the same way)
App& g_app = *new App;

// Sequence recording (development, Ctrl+Shift+F8 with "Record detailed diagnostics" ticked): every game frame the presenter
// takes in - its picture shrunk to about 1080 lines, depth, motion vectors, the HUD layer's coverage - and per frame the
// camera and what the presenter decided (frames.txt), for dev/seq_replay.cpp: the pipeline run over the whole clip as in
// the game, each frame's warp scored against the game's next real frame. The render thread only queues the GPU's copies
// (Renderer::record_frame); a collector thread at a low priority takes them into memory as they finish - nothing is
// written while the game runs the clip (compressing and writing alongside, at the presenter's high priority, took the
// game's CPU: Armored Core VI at 9 fps) - and once the clip ends, writes them out at the lowest priority, uncompressed
// (XPRESS saved 17%), to %LOCALAPPDATA%\FrameWarp\recordings\<game exe>\seq_N. A clip ends when the key is pressed
// again, after kRecMaxSeconds, or when kRecMaxBytes are held (~27 MB a frame: ~4 s at 50 fps).
void logf(const char* format, ...);

// Development (dev key TestBench=1 -> FW_TESTBENCH; src/shared/test_bench.hpp, dev/testgame): every refresh handed to the XPAR
// test game's scorer - the picture presented (a copy of the back buffer into a ring of shared textures, made in finish_frame) and
// what it was drawn from. Off: nothing of it runs.
struct BenchDoor {
    bool on = false;
    HANDLE mapping = nullptr;
    bench::Header* h = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> tex[bench::kSlots];
    HANDLE tex_handle[bench::kSlots]{};
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    HANDLE fence_handle = nullptr;
    UINT64 value = 0;
    std::uint32_t w = 0, hgt = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ID3D12Device* device = nullptr;
    int next_slot = 0;
    std::int64_t written = 0;
    struct FrameQpc { std::uint64_t frame; std::int64_t qpc; };
    FrameQpc frames[64]{};
    int frame_pos = 0;

    void note_frame(std::uint64_t frame, std::int64_t qpc_present) {
        if (!on) return;
        frames[frame_pos] = {frame, qpc_present};
        frame_pos = (frame_pos + 1) % 64;
    }
    std::int64_t frame_qpc(std::uint64_t frame) const {
        for (const auto& f : frames) if (f.frame == frame && f.qpc) return f.qpc;
        return 0;
    }
    bool ensure(DWORD pid, Renderer& r) {
        if (!h) {
            const std::wstring name = L"Local\\XPAR_Bench_" + std::to_wstring(pid);
            mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(bench::Header), name.c_str());
            if (!mapping) { on = false; return false; }
            h = static_cast<bench::Header*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(bench::Header)));
            if (!h) { on = false; return false; }
            std::memset(h, 0, sizeof(bench::Header));
            h->magic = bench::kMagic; h->version = bench::kVersion;
            logf("test bench: refreshes handed to the test game's scorer (%ls)", name.c_str());
        }
        if (!r.device() || !r.width() || !r.height()) return false;
        const DXGI_FORMAT f = r.swap_format();
        if (tex[0] && r.width() == w && r.height() == hgt && f == format && r.device() == device) return true;
        device = r.device(); w = r.width(); hgt = r.height(); format = f;
        for (int i = 0; i < bench::kSlots; ++i) {
            tex[i].Reset();
            if (tex_handle[i]) { CloseHandle(tex_handle[i]); tex_handle[i] = nullptr; }
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = w; d.Height = hgt; d.DepthOrArraySize = 1; d.MipLevels = 1;
            d.Format = f; d.SampleDesc.Count = 1;
            if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&tex[i]))) ||
                FAILED(device->CreateSharedHandle(tex[i].Get(), nullptr, GENERIC_ALL,
                                                  (L"Local\\XPAR_Bench_" + std::to_wstring(pid) + L"_tex" + std::to_wstring(i)).c_str(), &tex_handle[i]))) {
                logf("test bench: shared texture %d failed", i);
                tex[0].Reset();
                return false;
            }
        }
        if (!fence) {
            if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence))) ||
                FAILED(device->CreateSharedHandle(fence.Get(), nullptr, GENERIC_ALL, (L"Local\\XPAR_Bench_" + std::to_wstring(pid) + L"_fence").c_str(), &fence_handle))) {
                logf("test bench: shared fence failed");
                tex[0].Reset();
                return false;
            }
        }
        for (auto& b : h->slot_busy) b = 0;
        h->width = w; h->height = hgt; h->format = std::uint32_t(f);
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(&h->generation));
        logf("test bench: %ux%u, format %u", w, hgt, unsigned(f));
        return true;
    }
    // A free slot for this refresh's picture, the renderer's copy armed (-1: none free - the scorer is behind or not there).
    int arm(DWORD pid, Renderer& r) {
        if (!on || !ensure(pid, r)) return -1;
        for (int k = 0; k < bench::kSlots; ++k) {
            const int s = (next_slot + k) % bench::kSlots;
            if (h->slot_busy[s] == 0) {
                h->slot_busy[s] = 1;
                next_slot = (s + 1) % bench::kSlots;
                r.set_bench_copy(tex[s].Get(), fence.Get(), ++value);
                return s;
            }
        }
        return -1;
    }
    void publish(bench::Refresh e) {
        if (!on || !h) return;
        ++written;
        e.serial = std::uint64_t(written);
        h->ring[(written - 1) % bench::kRing] = e;
        MemoryBarrier();
        h->written = written;
    }
};
BenchDoor g_bench;
std::atomic<bool> g_bench_input_owned{false};  // (TestBench: the test game's script drives the mouse - bench_input_thread)
struct SequenceRecorder {
    static constexpr double kRecMaxSeconds = 10.0;
    static constexpr std::size_t kRecMaxBytes = std::size_t(6) << 30;
    std::atomic<bool> active{false};      // frames being recorded
    std::atomic<bool> collecting{false};  // the collector still takes frames from the renderer
    std::atomic<bool> busy{false};        // a clip being collected or written
    std::filesystem::path dir;
    double started = 0;
    std::atomic<std::uint64_t> dropped{0};
    std::mutex mu;
    std::map<std::uint64_t, std::string> lines;  // per game frame: its frames.txt line, until the frame comes back
    // (what was on the screen: per game frame shown, the first refresh drawn for it - its displays.txt line: the warp's inputs
    // as the presenter gave them, for seq_replay FW_MATCH to redraw it - until its picture comes back)
    std::map<std::uint64_t, std::string> out_lines;
    std::string header;

    void note(std::uint64_t frame, std::string line) {
        std::lock_guard<std::mutex> lock(mu);
        lines[frame] = std::move(line);
    }
    void note_output(std::uint64_t frame, std::string line) {
        std::lock_guard<std::mutex> lock(mu);
        out_lines[frame] = std::move(line);
    }
    // (Page Down's clips: a 1280x720 window in the middle of the screen at full size, of every refresh drawn - display_<k>.bin,
    // displays.txt with each one's time - and of each game frame the warp read - source_<frame>.bin; no game frames for
    // seq_replay: ~0.66 GB a second at 120 Hz, the whole 10 s held. For judging fine detail and motion refresh by refresh)
    std::atomic<bool> crop{false};
    static constexpr std::uint32_t kCropW = 1280, kCropH = 720;
    void start(Renderer& renderer, const std::filesystem::path& root, const std::string& settings_line) {
        std::error_code ec;
        std::filesystem::create_directories(root, ec);
        int n = 0;
        for (const auto& e : std::filesystem::directory_iterator(root, ec)) {
            const std::wstring name = e.path().filename().wstring();
            if (name.rfind(L"seq_", 0) == 0) n = std::max(n, _wtoi(name.c_str() + 4));
        }
        dir = root / (L"seq_" + std::to_wstring(n + 1));
        header = settings_line;
        dropped = 0;
        {
            std::lock_guard<std::mutex> lock(mu);
            lines.clear();
            out_lines.clear();
        }
        started = now_seconds();
        busy = true; collecting = true; active = true;
        std::thread([this, &renderer]() { run(renderer); }).detach();
    }
    void run(Renderer& renderer) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        std::vector<std::pair<std::string, RecordedFrame>> clip, shown;
        std::vector<RecordedFrame> generated;  // (the game's generated images, by their frame's tag and number)
        std::vector<RecordedFrame> sources;    // (crop: the pictures the warp read, by game frame)
        std::size_t bytes = 0;
        for (;;) {
            RecordedFrame f;
            if (renderer.take_recorded(f)) {
                if (f.gen >= 0) {
                    bytes += f.colour.size();
                    generated.push_back(std::move(f));
                    if (bytes > kRecMaxBytes) active = false;
                    continue;
                }
                std::string line;
                {
                    std::lock_guard<std::mutex> lock(mu);
                    auto& from = f.output ? out_lines : lines;
                    const auto it = from.find(f.tag);
                    if (it != from.end()) { line = std::move(it->second); from.erase(from.begin(), std::next(it)); }
                }
                if (f.source) {
                    bytes += f.colour.size();
                    sources.push_back(std::move(f));
                    if (bytes > kRecMaxBytes) active = false;
                    continue;
                }
                if (f.output) {
                    if (line.empty()) continue;
                    bytes += f.colour.size();
                    shown.emplace_back(std::move(line), std::move(f));
                    if (bytes > kRecMaxBytes) active = false;
                    continue;
                }
                if (line.empty()) continue;
                bytes += f.colour.size() + f.depth.size() + f.motion.size() + f.ui.size() + f.stencil.size();
                clip.emplace_back(std::move(line), std::move(f));
                if (bytes > kRecMaxBytes) active = false;
                continue;
            }
            if (!active && !renderer.recording_in_flight()) break;
            Sleep(1);
        }
        collecting = false;
        const double secs = now_seconds() - started;
        // Written out once the clip is over, in Windows' background mode: the lowest CPU, disk and memory priority. (At the
        // lowest CPU priority alone the 6 GB going to the game's own SSD still took Armored Core VI from 30 to 16-18 fps for
        // ~15 s: its own reads waited, and the file cache filled with the clip pushed the game's data out.)
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        FILE* index = nullptr;
        if (_wfopen_s(&index, (dir / L"frames.txt").c_str(), L"w") == 0 && index) {
            std::fprintf(index, "%s", header.c_str());
            for (std::size_t i = 0; i < clip.size(); ++i) std::fprintf(index, "index %zu %s\n", i, clip[i].first.c_str());
            std::fclose(index);
        }
        std::uint64_t written = 0;
        std::map<std::uint64_t, std::size_t> index_of;  // (game frame -> its index in the clip: the generated images' file names)
        for (std::size_t i = 0; i < clip.size(); ++i) index_of[clip[i].second.tag] = i;
        for (std::size_t i = 0; i < clip.size(); ++i) {
            const RecordedFrame& f = clip[i].second;
            FILE* out = nullptr;
            if (_wfopen_s(&out, (dir / (L"frame_" + std::to_wstring(i) + L".bin")).c_str(), L"wb") == 0 && out) {
                // header: "FWRF", version 1, tag (2 words), cw, ch, dw, dh, then per block (colour, depth, motion, coverage) its
                // size twice (stored as it is), then the blocks
                const std::uint32_t head[8] = {0x46525746u, 1u, std::uint32_t(f.tag), std::uint32_t(f.tag >> 32), f.cw, f.ch, f.dw, f.dh};
                const std::vector<std::uint8_t>* blocks[4] = {&f.colour, &f.depth, &f.motion, &f.ui};
                std::uint64_t sizes[8];
                for (int k = 0; k < 4; ++k) sizes[k * 2] = sizes[k * 2 + 1] = blocks[k]->size();
                std::fwrite(head, sizeof(head), 1, out);
                std::fwrite(sizes, sizeof(sizes), 1, out);
                for (int k = 0; k < 4; ++k) if (!blocks[k]->empty()) std::fwrite(blocks[k]->data(), 1, blocks[k]->size(), out);
                std::fclose(out);
                written += sizeof(head) + sizeof(sizes) + sizes[0] + sizes[2] + sizes[4] + sizes[6];
            }
            // (StencilMask=1: the game's stencil on the depth's grid, a byte a pixel - seq_replay reads it when it is there)
            if (!f.stencil.empty() && _wfopen_s(&out, (dir / (L"stencil_" + std::to_wstring(i) + L".bin")).c_str(), L"wb") == 0 && out) {
                std::fwrite(f.stencil.data(), 1, f.stencil.size(), out);
                std::fclose(out);
                written += f.stencil.size();
            }
            clip[i].second = RecordedFrame{};  // (its memory back as soon as it is written)
        }
        // (what was on the screen: display_<k>.bin - the frame files' header, the colour block alone - and displays.txt)
        FILE* shown_index = nullptr;
        if (!shown.empty() && _wfopen_s(&shown_index, (dir / L"displays.txt").c_str(), L"w") == 0 && shown_index) {
            for (std::size_t i = 0; i < shown.size(); ++i) std::fprintf(shown_index, "display %zu %s\n", i, shown[i].first.c_str());
            std::fclose(shown_index);
        }
        for (std::size_t i = 0; i < shown.size(); ++i) {
            const RecordedFrame& f = shown[i].second;
            FILE* out = nullptr;
            if (_wfopen_s(&out, (dir / (L"display_" + std::to_wstring(i) + L".bin")).c_str(), L"wb") == 0 && out) {
                const std::uint32_t head[8] = {0x46525746u, 1u, std::uint32_t(f.tag), std::uint32_t(f.tag >> 32), f.cw, f.ch, 0u, 0u};
                std::uint64_t sizes[8] = {};
                sizes[0] = sizes[1] = f.colour.size();
                std::fwrite(head, sizeof(head), 1, out);
                std::fwrite(sizes, sizeof(sizes), 1, out);
                std::fwrite(f.colour.data(), 1, f.colour.size(), out);
                std::fclose(out);
                written += sizeof(head) + sizeof(sizes) + f.colour.size();
            }
            shown[i].second = RecordedFrame{};
        }
        for (RecordedFrame& f : sources) {
            FILE* out = nullptr;
            const std::uint64_t frame = f.tag & ~(std::uint64_t(1) << 61);
            if (_wfopen_s(&out, (dir / (L"source_" + std::to_wstring(frame) + L".bin")).c_str(), L"wb") == 0 && out) {
                const std::uint32_t head[8] = {0x46525746u, 1u, std::uint32_t(frame), std::uint32_t(frame >> 32), f.cw, f.ch, 0u, 0u};
                std::uint64_t sizes[8] = {};
                sizes[0] = sizes[1] = f.colour.size();
                std::fwrite(head, sizeof(head), 1, out);
                std::fwrite(sizes, sizeof(sizes), 1, out);
                std::fwrite(f.colour.data(), 1, f.colour.size(), out);
                std::fclose(out);
                written += sizeof(head) + sizeof(sizes) + f.colour.size();
            }
            f = RecordedFrame{};
        }
        // (frame generation: gen_<index>_<i>.bin - the game's generated image i of clip frame <index>, as the game made it, in the
        // display files' layout; a frame not in the clip, its images not written)
        std::size_t generated_written = 0;
        for (RecordedFrame& f : generated) {
            const auto it = index_of.find(f.tag);
            if (it == index_of.end()) continue;
            FILE* out = nullptr;
            if (_wfopen_s(&out, (dir / (L"gen_" + std::to_wstring(it->second) + L"_" + std::to_wstring(f.gen) + L".bin")).c_str(), L"wb") == 0 && out) {
                const std::uint32_t head[8] = {0x46525746u, 1u, std::uint32_t(f.tag), std::uint32_t(f.tag >> 32), f.cw, f.ch, 0u, 0u};
                std::uint64_t sizes[8] = {};
                sizes[0] = sizes[1] = f.colour.size();
                std::fwrite(head, sizeof(head), 1, out);
                std::fwrite(sizes, sizeof(sizes), 1, out);
                std::fwrite(f.colour.data(), 1, f.colour.size(), out);
                std::fclose(out);
                written += sizeof(head) + sizeof(sizes) + f.colour.size();
                ++generated_written;
            }
            f = RecordedFrame{};
        }
        if (generated_written) logf("sequence recording: %zu of the game's generated images written with the clip", generated_written);
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
        logf("sequence recording written: %zu frames and %zu shown over %.1f s (%llu not recorded: slots full - the clip has gaps there), %.2f GB in %.0f s: %ls",
             clip.size(), shown.size(), secs, static_cast<unsigned long long>(dropped.load()), double(written) / 1e9, now_seconds() - started - secs, dir.c_str());
        busy = false;
    }
};
SequenceRecorder& g_rec = *new SequenceRecorder;

// Files (the log and the recordings) are written by a background thread. A disk write can take several
// ms (a slow or busy drive, antivirus), and the refresh loop must never wait for one: written in place, a
// full 64 KB recording buffer went to disk on the refresh thread about once a second and cost a refresh
// each time. Text is handed over here and written out a few times a second.
class FileWriter {
public:
    void write(FILE* f, const char* text, std::size_t n) {
        if (!f || !n) return;
        std::lock_guard lock(mutex_);
        for (auto& p : pending_) if (p.first == f) { p.second.append(text, n); return; }
        pending_.emplace_back(f, std::string(text, n));
    }
    void vprintf(FILE* f, const char* format, va_list args) {
        char buffer[1024];
        const int n = std::vsnprintf(buffer, sizeof(buffer), format, args);
        if (n > 0) write(f, buffer, std::min<std::size_t>(std::size_t(n), sizeof(buffer) - 1));
    }
    // A whole small file to (re)write (the camera profile); the newest text for a path wins.
    void replace(const std::filesystem::path& path, std::string text) {
        std::lock_guard lock(mutex_);
        for (auto& r : replace_) if (r.first == path) { r.second = std::move(text); return; }
        replace_.emplace_back(path, std::move(text));
    }
    // Writes everything handed over so far, on the calling thread (exit, device loss).
    void flush_now() {
        std::lock_guard io(io_mutex_);
        std::vector<std::pair<FILE*, std::string>> batch;
        std::vector<std::pair<std::filesystem::path, std::string>> files;
        { std::lock_guard lock(mutex_); batch.swap(pending_); files.swap(replace_); }
        for (auto& [f, text] : batch) { std::fwrite(text.data(), 1, text.size(), f); std::fflush(f); }
        for (auto& [path, text] : files) {
            std::error_code ec;
            std::filesystem::create_directories(path.parent_path(), ec);
            std::ofstream out(path, std::ios::binary);
            out << text;
        }
    }
    void start() {
        if (thread_.joinable()) return;
        thread_ = std::thread([this] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            for (;;) {
                {
                    std::unique_lock lock(stop_mutex_);
                    if (wake_.wait_for(lock, std::chrono::milliseconds(250), [this] { return stop_; })) return;
                }
                flush_now();
            }
        });
    }
    void stop() {
        if (!thread_.joinable()) return;
        { std::lock_guard lock(stop_mutex_); stop_ = true; }
        wake_.notify_one();
        thread_.join();
        flush_now();
    }
private:
    std::mutex mutex_, io_mutex_, stop_mutex_;
    std::condition_variable wake_;
    bool stop_ = false;
    std::vector<std::pair<FILE*, std::string>> pending_;
    std::vector<std::pair<std::filesystem::path, std::string>> replace_;
    std::thread thread_;
};
FileWriter& g_files = *new FileWriter;
void wr(FILE* f, const char* format, ...) {
    if (!f) return;
    va_list args; va_start(args, format);
    g_files.vprintf(f, format, args);
    va_end(args);
}

// Detailed diagnostics (Settings::record_diagnostics, opt-in - 2026-11-10, user: a shipped build debugs nothing and writes no
// file unless the option is on; [FrameWarp] DiagnosticsOn=1 turns it on in the test games): presenter.log and every log line,
// and the work done only for them, only while on. The log is opened the first time they are switched on (the add-on hands the
// option over at launch, FW_DIAG, so a run started with it on logs from its first line); the previous run's logs moved aside then.
std::atomic<bool> g_diag{false};
bool diag() { return g_diag.load(std::memory_order_relaxed); }
void logf(const char* format, ...);
void set_diagnostics(bool on) {
    static bool opened = false;
    if (on && !opened) {
        opened = true;
        // Keep the previous run's logs: after a crash the user restarts the presenter, and that run is the one we need.
        std::error_code ec;
        std::filesystem::create_directories(g_app.data_dir / L"logs", ec);
        const auto previous = g_app.data_dir / L"logs" / L"previous";
        std::filesystem::remove_all(previous, ec);
        std::filesystem::create_directories(previous, ec);
        for (const auto& entry : std::filesystem::directory_iterator(g_app.data_dir / L"logs", ec))
            if (entry.is_regular_file(ec)) std::filesystem::rename(entry.path(), previous / entry.path().filename(), ec);
        g_app.log = _wfsopen((g_app.data_dir / L"logs" / L"presenter.log").c_str(), L"w", _SH_DENYNO);
        g_diag.store(true);
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        logf("FrameWarp presenter " FW_VERSION ", qpc frequency %lld", fq.QuadPart);
        if (g_app.data_dir != g_app.base_dir) logf("the FrameWarp folder is read-only: logs and calibration are kept in %ls", g_app.data_dir.c_str());
        if (g_app.in_process) logf("running inside the game's process, on its D3D12 device");
        return;
    }
    g_diag.store(on);
}

// Detailed CSV recordings (opt-in): opened the first time they are switched on, written only while on,
// closed at exit (the window thread writes mouse input too).
std::atomic<bool> g_recording{false};
FILE* rec(FILE* f) { return g_recording.load(std::memory_order_acquire) ? f : nullptr; }
void open_recordings() {
    static bool opened = false;
    if (!opened) {
        opened = true;
        auto open_csv = [](const wchar_t* name, const char* header) {
            FILE* f = _wfsopen((g_app.data_dir / L"logs" / name).c_str(), L"w", _SH_DENYNO);
            if (f) { std::setvbuf(f, nullptr, _IOFBF, 1 << 16); wr(f, "%s\n", header); }
            return f;
        };
        g_app.csv_events = open_csv(L"events.csv", "qpc,kind,tid,frame,extra");
        g_app.csv_mouse = open_csv(L"mouse.csv", "qpc,dx,dy");
        g_app.csv_stick = open_csv(L"stick.csv", "qpc,x,y");
        g_app.csv_upscaler = open_csv(L"upscaler.csv",
            "qpc,ngx_feature,ngx_create_flags,ngx_render_w,ngx_render_h,ngx_out_w,ngx_out_h,ngx_subrect_w,ngx_subrect_h,ngx_depth_w,ngx_depth_h,ngx_depth_format,"
            "ngx_mv_w,ngx_mv_h,ngx_mv_format,ngx_mv_scale_x,ngx_mv_scale_y,ngx_jitter_x,ngx_jitter_y,"
            "fsr_create_flags,fsr_render_w,fsr_render_h,fsr_out_w,fsr_out_h,fsr_mv_scale_x,fsr_mv_scale_y,fsr_jitter_x,fsr_jitter_y,fsr_near,fsr_far,fsr_fov");
        g_app.csv_hooks = open_csv(L"hooks.csv",
            "qpc,sl_constants,sl_tags,sl_tags_for_frame,sl_markers,sl_evaluate,sl_new_frame_token,sl_set_feature_loaded,sl_allocate,sl_free,"
            "sl_get_feature_function,ngx_creates,ngx_dlss_creates,ngx_evaluates,ngx_dlss_evaluates,ngx_feature1,ngx_feature11,ngx_feature13,"
            "ngx_published,ngx_joined,fsr_creates,fsr_dispatches,fsr_published,generation_calls,presents,frames,frames_published,slots_dropped");
        g_app.csv_probe = open_csv(L"probe.csv",
            "row,cand,locked,area,same_min,same_max,world_min,world_max,ref_possible,ref,hud_tiles,covered,beyond,kept,repeated,fail,pick,qpc,usual,usual_now,tiles,cut,detect_telling");
        g_app.csv_motion = open_csv(L"motion.csv", "qpc,frame,samples,moving_fraction,agree_x,agree_y,render_w,render_h,camera_fit");
        g_app.csv_sources = open_csv(L"sources.csv",
            "frame,qpc_sim,qpc_constants,qpc_present,qpc_ingest,px,py,pz,fx,fy,fz,ux,uy,uz,rx,ry,rz,fov,aspect,reset,mouse_gate,has_depth,has_hudless,"
            "p00,p01,p02,p03,p10,p11,p12,p13,p20,p21,p22,p23,p30,p31,p32,p33,"
            "c00,c01,c02,c03,c10,c11,c12,c13,c20,c21,c22,c23,c30,c31,c32,c33");
        {
            std::string header = "frame,mode,near_spots,measured,turn2,motion_dot_turn,w_turn2,w_motion_dot_turn,w_sum_x1000,share_sum_x250,"
                                 "motion_len_x10,turn_len_x10,info_sum,motion_over_2turn";
            for (int b = 12; b < 24; ++b) header += ",band_a" + std::to_string(b);
            for (int b = 12; b < 24; ++b) header += ",band_b" + std::to_string(b);
            g_app.csv_share = open_csv(L"share.csv", header.c_str());
        }
        g_app.csv_outputs = open_csv(L"outputs.csv",
            "qpc,source_frame,warped,yaw,pitch,horizon_ms,gpu_ms,mark,t_submit,t_gpu_start,t_gpu_end,last_present,present_count,present_refresh,"
            "sync_refresh,sync_qpc,stats_hr,t_wake,cam_x,cam_y,cam_z,cam_fx,cam_fy,cam_fz,orbit_used,orbit_learned,orbit_consistent,orbit_side,orbit_lift");
    }
    g_recording.store(true, std::memory_order_release);
}

void logf(const char* format, ...) {
    if (!g_diag.load(std::memory_order_relaxed) || !g_app.log) return;
    char line[1100];
    int n = std::snprintf(line, 32, "[%.3f] ", now_seconds());
    va_list args; va_start(args, format);
    const int m = std::vsnprintf(line + n, sizeof(line) - n - 1, format, args);
    va_end(args);
    if (m > 0) n += std::min(m, int(sizeof(line)) - n - 2);
    line[n++] = '\n';
    g_files.write(g_app.log, line, std::size_t(n));
    if (g_app.in_process) g_files.flush_now();  // (inside the game a crash takes the presenter with it: every line on disk)
}

// Detailed diagnostics: the add-on's call counters once a second (hooks.csv) - which calls stop when the frames
// stop; also while paused.
void record_hooks(const Shared& sh, double now) {
    static double last = 0;
    // (what the game hands its upscaler, also in presenter.log whenever it changes - recording or not)
    {
        const auto& n = sh.ngx;
        static char logged[320] = "";
        char line[320];
        if (n.dlss_feature) {
            static const std::pair<std::uint32_t, const char*> kMasks[] = {
                {kNgxMaskTransparency, "transparency"}, {kNgxMaskParticles, "particles"}, {kNgxMaskAnimatedTexture, "animated textures"},
                {kNgxMaskBiasCurrentColor, "bias current colour"}, {kNgxMaskTransparencyLayer, "transparency layer"},
                {kNgxMaskTransparencyOpacity, "transparency opacity"}, {kNgxMaskTransparencyMvecs, "transparency motion vectors"},
                {kNgxMaskDisocclusion, "disocclusion"}, {kNgxMaskResponsivity, "responsivity"}};
            char masks[160] = "";
            for (const auto& [bit, name] : kMasks)
                if (n.masks & bit) std::snprintf(masks + std::strlen(masks), sizeof(masks) - std::strlen(masks), "%s%s", masks[0] ? ", " : "", name);
            std::snprintf(line, sizeof(line), "DLSS inputs: feature %u, flags 0x%x, render %ux%u -> %ux%u, subrect %ux%u, depth %ux%u fmt %u, motion vectors %ux%u fmt %u, "
                          "scale %.6g x %.6g; optional masks: %s", n.dlss_feature, n.create_flags, n.render_w, n.render_h, n.out_w, n.out_h, n.subrect_w,
                          n.subrect_h, n.depth_w, n.depth_h, n.depth_format, n.mv_w, n.mv_h, n.mv_format, n.mv_scale[0], n.mv_scale[1],
                          masks[0] ? masks : "none");
            if (n.masks & kNgxMaskBiasCurrentColor)
                std::snprintf(line + std::strlen(line), sizeof(line) - std::strlen(line), " (bias mask %ux%u fmt %u)", n.bias_w, n.bias_h, n.bias_format);
            if (std::strcmp(line, logged) != 0) { logf("%s", line); std::snprintf(logged, sizeof(logged), "%s", line); }
        }
    }
    {
        const auto& f = sh.fsr;
        static char logged[200] = "";
        char line[200];
        if (f.upscale_dispatches) {
            std::snprintf(line, sizeof(line), "FSR inputs: render %ux%u -> %ux%u, flags 0x%x; reactive mask %s, transparency & composition mask %s", f.render_w,
                          f.render_h, f.out_w, f.out_h, f.create_flags, (f.masks & 1) ? "yes" : "none", (f.masks & 2) ? "yes" : "none");
            if (f.masks & 1) std::snprintf(line + std::strlen(line), sizeof(line) - std::strlen(line), " (reactive %ux%u)", f.reactive_w, f.reactive_h);
            if (f.masks & 2)
                std::snprintf(line + std::strlen(line), sizeof(line) - std::strlen(line), " (composition %ux%u)", f.composition_w, f.composition_h);
            if (std::strcmp(line, logged) != 0) { logf("%s", line); std::snprintf(logged, sizeof(logged), "%s", line); }
        }
    }
    {
        // The Streamline buffer types the game tags (sl_consts.h numbers; optional hints such as a reactive, transparency
        // or bias-current-colour mask show up as extra types), whenever the set, a size or a format changes.
        const auto& h = sh.hooks;
        static char logged[600] = "";
        char line[600] = "Streamline tags:";
        bool any = false;
        for (int t = 0; t < 64; ++t)
            if (h.tag_count[t]) {
                any = true;
                std::snprintf(line + std::strlen(line), sizeof(line) - std::strlen(line), " %d (%ux%u fmt %u)", t, h.tag_width[t], h.tag_height[t],
                              h.tag_format[t]);
            }
        if (any && std::strcmp(line, logged) != 0) { logf("%s", line); std::snprintf(logged, sizeof(logged), "%s", line); }
    }
    if (now - last < 1.0 || (!rec(g_app.csv_hooks) && !rec(g_app.csv_upscaler))) return;
    last = now;
    if (rec(g_app.csv_upscaler)) {
        const auto &n = sh.ngx; const auto &f = sh.fsr;
        wr(g_app.csv_upscaler, "%lld,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%.6g,%.6g,%.4f,%.4f,%u,%u,%u,%u,%u,%.6g,%.6g,%.4f,%.4f,%.6g,%.6g,%.6g\n",
           static_cast<long long>(qpc_now()), n.dlss_feature, n.create_flags, n.render_w, n.render_h, n.out_w, n.out_h, n.subrect_w, n.subrect_h,
           n.depth_w, n.depth_h, n.depth_format, n.mv_w, n.mv_h, n.mv_format, n.mv_scale[0], n.mv_scale[1], n.jitter[0], n.jitter[1],
           f.create_flags, f.render_w, f.render_h, f.out_w, f.out_h, f.mv_scale[0], f.mv_scale[1], f.jitter[0], f.jitter[1], f.near_plane, f.far_plane, f.fov);
    }
    if (!rec(g_app.csv_hooks)) return;
    const auto &h = sh.hooks; const auto &n = sh.ngx; const auto &f = sh.fsr;
    wr(g_app.csv_hooks, "%lld,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%ld,%ld,%ld,%u,%u\n",
       static_cast<long long>(qpc_now()), h.constants_calls, h.tag_calls, h.tag_for_frame_calls, h.marker_calls, h.export_calls[3],
       h.export_calls[2], h.export_calls[5], h.export_calls[6], h.export_calls[7], h.export_calls[8], n.create_calls, n.dlss_creates,
       n.evaluate_calls, n.dlss_calls, n.feature_calls[1], n.feature_calls[11], n.feature_calls[13], n.frames_published, n.frames_joined,
       f.upscale_creates, f.upscale_dispatches, f.frames_published, static_cast<long>(sh.generation_calls), static_cast<long>(sh.presents_total),
       static_cast<long>(sh.frames_total), h.frames_published, h.slots_dropped);
}

// Detailed diagnostics switched on/off, and the game-side timeline dumped while they are on (also while
// FrameWarp steps aside for the game's frame generation).
void record_timeline(Shared& sh, const Settings& settings) {
    if ((settings.record_diagnostics != 0) != g_recording.load()) {
        if (settings.record_diagnostics) { set_diagnostics(true); open_recordings(); logf("detailed diagnostics: recording to the logs folder"); }
        else { g_recording = false; logf("detailed diagnostics: off"); set_diagnostics(false); }
    }
    if (rec(g_app.csv_events)) {
        const std::int64_t count = sh.timeline_count;
        if (count - g_app.events_read > kTimeline) g_app.events_read = count - kTimeline;
        for (; g_app.events_read < count; ++g_app.events_read) {
            const auto& e = sh.timeline[g_app.events_read % kTimeline];
            wr(g_app.csv_events, "%lld,%u,%u,%llu,%llu\n", e.qpc, e.kind, e.tid,
                         static_cast<unsigned long long>(e.frame), static_cast<unsigned long long>(e.extra));
        }
    }
}

void set_status(const char* format, ...) {
    if (!g_app.shared) return;
    va_list args; va_start(args, format);
    std::vsnprintf(g_app.shared->presenter.message, sizeof(g_app.shared->presenter.message), format, args);
    va_end(args);
}


// Video memory, logged when it moves: the adapter's total dedicated usage (all processes, via the
// "GPU Adapter Memory" counters) and the presenter's own usage and budget.
struct VramMonitor {
    PDH_HQUERY query = nullptr;
    PDH_HCOUNTER counter = nullptr;
    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
    wchar_t luid_tag[64]{};
    double last_log = 0, logged_total = -1, last_poll = 0;
    // (the latest reading, every 2 s; pressure_until: the warning holds 10 s past the last tight reading)
    double total_mb = -1, size_mb = 0, own_mb = 0, budget_mb = 0, pressure_until = -1;
    void init(const LUID& luid) {
        Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter));
        DXGI_ADAPTER_DESC1 desc{};
        if (adapter && SUCCEEDED(adapter->GetDesc1(&desc))) size_mb = double(desc.DedicatedVideoMemory) / 1048576.0;
        std::swprintf(luid_tag, 64, L"luid_0x%08lX_0x%08lX", static_cast<unsigned long>(luid.HighPart), luid.LowPart);
        if (PdhOpenQueryW(nullptr, 0, &query) == ERROR_SUCCESS &&
            PdhAddEnglishCounterW(query, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &counter) == ERROR_SUCCESS)
            PdhCollectQueryData(query);
        else counter = nullptr;
    }
    double adapter_total_mb() {
        if (!counter || PdhCollectQueryData(query) != ERROR_SUCCESS) return -1;
        DWORD size = 0, count = 0;
        PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &size, &count, nullptr);
        if (!size) return -1;
        std::vector<unsigned char> buffer(size);
        auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
        if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &size, &count, items) != ERROR_SUCCESS) return -1;
        double total = 0;
        for (DWORD i = 0; i < count; ++i)
            if (_wcsnicmp(items[i].szName, luid_tag, wcslen(luid_tag)) == 0) total += items[i].FmtValue.doubleValue;
        return total / (1024.0 * 1024.0);
    }
    // (inside the game the process's use and budget are the game's and XPAR's together - the right ones for the guard:
    // its steps free XPAR's part of them)
    static const char* who() { return g_app.in_process ? "game + presenter" : "presenter"; }
    // (fast: every 0.25 s instead of 2 - while the memory guard has let something go, so it comes back as soon as there is room)
    void poll(double now, const char* reason = nullptr, bool fast = false) {
        if (!reason && now - last_poll < (fast ? 0.25 : 2.0)) return;
        last_poll = now;
        const double total = adapter_total_mb();
        DXGI_QUERY_VIDEO_MEMORY_INFO own{};
        if (adapter) adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &own);
        total_mb = total; own_mb = own.CurrentUsage / 1048576.0; budget_mb = own.Budget / 1048576.0;
        // Windows shrinks a process's budget when the GPU's memory runs out: less than a quarter of headroom
        // left means the game and XPAR together no longer fit (they start to stutter and drop frames). So does
        // the card itself being 95% full, whatever XPAR's own budget says (DOOM Eternal at 4K on an 8 GB card:
        // 7.7 of 8 GB in use, XPAR's budget briefly tight and then roomier again - the warning came and went
        // within 10 s while both kept stuttering, at 10 game fps).
        const bool own_tight = own.Budget && double(own.Budget) < double(own.CurrentUsage) * 1.25;
        const bool card_full = size_mb > 0 && total > 0 && total >= 0.95 * size_mb;
        if (own_tight || card_full) {
            if (pressure_until < now) logf("vram nearly full: %s %.0f MB of a %.0f MB budget, adapter %.0f of %.0f MB in use", who(), own_mb, budget_mb,
                                           total, size_mb);
            pressure_until = now + 30.0;
        }
        if (!reason && std::abs(total - logged_total) < 100 && now - last_log < 30.0) return;
        logf("vram%s%s: adapter %.0f MB used (all processes) | %s %.0f MB, budget %.0f MB", reason ? " at " : "", reason ? reason : "",
             total, who(), own.CurrentUsage / 1048576.0, own.Budget / 1048576.0);
        logged_total = total; last_log = now;
    }
};

// Video memory guard. Windows gives the presenter a budget of the GPU's memory, which shrinks as the game takes more;
// past it, the presenter's textures are moved out to system memory and every pass - and the game with them - slows down
// tenfold (Enshrouded on an 8 GB card at 4K output: 16 -> 0.3 game frames taken in per second, the game at 10 fps).
// Close to the budget the parts that can go are let go of, a step every few seconds: 1 the sight reticle layers, 2 the
// background memory, 3 XPAR steps aside (nothing drawn: the game as it is, as with reprojection off - its textures,
// untouched, are the first Windows moves out) - only past 98% of the budget, an edge case (92% until 2026-10-21). Back once
// what the presenter uses now and what the steps freed (measured at the reading after each) fit within 90% of the budget
// again, for 5 s - every step that fits at once (until 2026-10-21: 80%, 20 s and one step at a time - a minute or more after
// the game had freed the memory). When it has to step up again within 30 s of coming back it waits longer: 10, 20, 30 s;
// 5 s again after two quiet minutes (the user, 2026-10-21). The HUD and the warp itself are never cut down: what is shown
// is as good as before, or the game as it is.
// (Until 2026-10-20 it waited for the use at the time of the step to fit: Cyberpunk on one 8 GB card at 4K let its memory
// go at 1182 MB, then used 589 once the upscaler-output copies went - and the memory never came back: the screen's edge
// and what the gun uncovers guessed for the rest of the session, as if the memory reset.)
struct MemoryGuard {
    int level = 0;
    double changed = -1e9, roomy_since = -1, polled = -1, recovered = -1e9, hold = 5.0;
    double before_mb[4] = {}, freed_mb[4] = {};  // (the use when it stepped up to each level, and what that step freed)
    bool measuring = false;
    static const char* what(int level) {
        return level == 1 ? "the sight reticle layers" : level == 2 ? "the background memory" : "XPAR itself (stepped aside, the game as it is)";
    }
    // (on every new reading; true when the level changed)
    bool update(const VramMonitor& v, double now) {
        if (v.last_poll == polled || v.budget_mb <= 0) return false;
        polled = v.last_poll;
        if (measuring && level > 0 && now - changed >= 2.0) {  // (the step's textures retired by now)
            freed_mb[level] = std::max(0.0, before_mb[level] - v.own_mb);
            measuring = false;
        }
        if (now - recovered > 120.0 && now - changed > 120.0) hold = 5.0;  // (quiet for two minutes: back after 5 s again)
        if (v.own_mb > 0.98 * v.budget_mb && level < 3 && now - changed >= 4.0) {
            if (now - recovered < 30.0) hold = std::min(hold * 2.0, 30.0);  // (5, 10, 20, 30 s)
            before_mb[++level] = v.own_mb; freed_mb[level] = 0; measuring = true; changed = now; roomy_since = -1;
            logf("video memory short: %s %.0f MB of a %.0f MB budget - %s let go of", VramMonitor::who(), v.own_mb, v.budget_mb, what(level));
            return true;
        }
        if (level > 0 && !measuring && v.own_mb + freed_mb[level] < 0.9 * v.budget_mb) {
            if (roomy_since < 0) roomy_since = now;
            if (now - roomy_since >= hold) {
                // (every step whose memory fits too, at once)
                double back = 0;
                while (level > 0 && v.own_mb + back + freed_mb[level] < 0.9 * v.budget_mb) {
                    back += freed_mb[level];
                    logf("video memory: room again (%.0f MB used + %.0f MB freed, a %.0f MB budget) - %s back", v.own_mb, back, v.budget_mb, what(level));
                    --level;
                }
                changed = recovered = now; roomy_since = -1;
                return true;
            }
        } else roomy_since = -1;
        return false;
    }
};

// Feature test (development - Settings::dev_features_off, the panel's "Feature test", shown with ShowAllSettings=1): each
// category of work switched off over the settings by what it does in the picture, so that a game shows what each costs and
// what it gives. Each change first writes the GPU lines of the time before it (main loop, g_feature_flush), then the new state.
bool g_tether_env = true;          // (ContinuousWarp as the game's ini has it: the field is off only while the test switches it off)
bool g_speed_env = true;           // (FieldBlocksBySpeed, on unless =0 - FW_TETHER_SPEED)
bool g_flow_light_env = false;     // (FlowLight, off unless =1 - FW_FLOW_LIGHT: it moved edges in scenes without game vectors)
// (the no-stretch fill / outline unless the panel picks one - FW_TETHER_FILL, FW_TETHER_OUTLINE; defaults since 2026-11-29:
// fill 7 steady across game frames, outline 1 px movers only)
int g_fill_env = 7, g_outline_env = 3;
std::uint32_t g_features_off = 0;  // (the categories off as last applied)
std::uint32_t g_features_before = 0;
bool g_feature_flush = false;      // (a change: the GPU lines now, for the time before it)
std::string feature_names(std::uint32_t off) {
    static const char* const names[] = {"weapon/character carried", "no tears (continuous warp)", "HUD kept still", "background memory",
                                        "movement between frames", "dithered edges", "passes limited to where they matter",
                                        "field solve near steps only (8 x 2, 4 x 3)", "blend only near movers",
                                        "field solve steps per area", "progressive work (2026-11-20)",
                                        "fewer interruptions of the game (2026-11-21)",
                                        "continuous warp: no stretch (gaps filled)"};
    std::string picks;
    if (const std::uint32_t f = (off >> kDevFillShift) & 15u) picks += " | gap fill " + std::to_string(f - 1);
    if (const std::uint32_t o = (off >> kDevOutlineShift) & 7u) picks += o == 1 ? " | outline 2 px" : o == 2 ? " | outline 1 px" : o == 3 ? " | no outline" : " | outline 1 px, movers only";
    if (!(off & 8191u)) return "everything on, as shipped" + picks;
    std::string out;
    for (const int i : {0, 1, 2, 3, 4, 5, 6, 8, 10, 11, 12})  // (categories: off when set)
        if (off & (1u << i)) { out += out.empty() ? "off: " : ", "; out += names[i]; }
    for (const int i : {7, 9})  // (variants: on when set)
        if (off & (1u << i)) { out += out.empty() ? "variant: " : (out.find("variant") == std::string::npos ? " | variant: " : ", "); out += names[i]; }
    return out + picks;
}
void apply_feature_test(Settings& s, Renderer& renderer) {
    // (development, FW_DEV_OFF=<DevFeature bits>: categories off from the start without the panel - the test game's batches)
    static const std::uint32_t env_off = [] {
        wchar_t b[32]{};
        const std::uint32_t v = GetEnvironmentVariableW(L"FW_DEV_OFF", b, 32) ? std::uint32_t(_wtoi(b)) : 0u;
        if (v) logf("Feature test from FW_DEV_OFF: categories %u off (development)", v);
        return v;
    }();
    s.dev_features_off |= env_off;
    const std::uint32_t off = s.dev_features_off & (8191u | kDevPicks);
    if (off & kDevCarried) { s.keep_attached = 0; s.follow_share = 0; s.hold_characters = 0; s.hold_reticles = 0; }
    if (off & kDevHud) { s.no_warp_mask = 0; s.use_ui_tags = 0; s.game_hud_layers = 0; s.hud_learn = 0; s.hud_fill = 0; }
    if (off & kDevMemory) s.background_memory = 0;
    if (off & kDevBetween) s.object_interp = 0;
    if (off & kDevEdges) s.edge_fill = 0;
    renderer.set_tether(g_tether_env && !(off & kDevTether));
    renderer.set_pass_limits(!(off & kDevLimits));
    renderer.set_tether_skip(!(off & (kDevLimits | kDevProgressive)));  // (the solve's untorn blocks left - one of the pass limits)
    renderer.set_tether_by_speed(g_speed_env && !(off & kDevProgressive));
    renderer.set_hud_sparse(!(off & kDevProgressive));
    renderer.set_seek_layer(!(off & kDevProgressive));
    renderer.set_progressive_exact(!(off & kDevProgressive));
    renderer.set_flow_light(g_flow_light_env && !(off & kDevProgressive));
    renderer.set_seek_rim(!(off & kDevProgressive));
    renderer.set_quiet_skips(!(off & kDevFewerSubmits));
    renderer.set_one_piece(!(off & kDevFewerSubmits));
    renderer.set_blend_near_movers(!(off & kDevBlendNear));
    renderer.set_tether_adaptive((off & kDevAdaptSolve) != 0);
    renderer.set_tether_dither(!(off & kDevTetherDither));  // (on by default since 2026-11-29)
    const std::uint32_t fill_pick = (off >> kDevFillShift) & 15u, outline_pick = (off >> kDevOutlineShift) & 7u;
    renderer.set_tether_fill(fill_pick ? int(fill_pick) - 1 : g_fill_env);
    renderer.set_tether_outline(outline_pick ? int(outline_pick) - 1 : g_outline_env);
    if (off == g_features_off) return;
    const std::uint32_t now_off = off & ~g_features_off;
    if (now_off & kDevMemory) renderer.release_memory();          // (made again once it is used again)
    if (now_off & kDevCarried) renderer.release_reticle_layers();  // (...the same)
    g_features_before = g_features_off;
    g_features_off = off;
    g_feature_flush = true;
}

// Scale that maps the game's motion vectors to uv (per axis), measured against the camera-only motion of
// every pixel. Only frames that fit almost perfectly count (cuts, camera animations and large moving
// areas do not), and the scale locks once several agree. Motion vectors in render pixels (Unreal) are
// recognised and then follow the render resolution, so DLSS preset changes need no relearning.
struct MotionVectorScale {
    double quality = 0, moving_fraction = 0;
    bool valid = false, pixel_units = false;
    double locked[2] = {};     // uv per unit (generic) or +-1 per render pixel (pixel units)
    double candidate[2] = {};
    bool candidate_pixels = false;
    int agree = 0;
    // Returns true when the locked value changed.
    bool add(const MotionFit& f, double render_w, double render_h) {
        if (f.samples < 1000) return false;
        moving_fraction = f.moving / f.samples;
        if ((f.cc[0] + f.cc[1]) / f.samples < 1e-8) return false;  // camera nearly still: no information
        double scale[2], q = 1;
        for (int k = 0; k < 2; ++k) {
            if (f.gg[k] <= 0 || f.cc[k] <= 0) return false;
            scale[k] = f.gc[k] / f.gg[k];
            const double residual = scale[k] * scale[k] * f.gg[k] - 2 * scale[k] * f.gc[k] + f.cc[k];
            q = std::min(q, 1.0 - residual / f.cc[k]);
        }
        quality = q;
        if (q < 0.97) return false;
        const double px = scale[0] * render_w, py = scale[1] * render_h;
        const bool pixels = std::fabs(std::fabs(px) - 1) < 0.03 && std::fabs(std::fabs(py) - 1) < 0.03;
        double value[2] = {pixels ? (px > 0 ? 1.0 : -1.0) : scale[0], pixels ? (py > 0 ? 1.0 : -1.0) : scale[1]};
        // Other common conventions: motion vectors already in uv (scale 1, RE Engine) or in NDC (0.5).
        if (!pixels)
            for (const double unit : {1.0, 0.5})
                if (std::fabs(std::fabs(scale[0]) / unit - 1) < 0.05 && std::fabs(std::fabs(scale[1]) / unit - 1) < 0.05) {
                    value[0] = scale[0] > 0 ? unit : -unit;
                    value[1] = scale[1] > 0 ? unit : -unit;
                    break;
                }
        const bool same = candidate[0] != 0 && pixels == candidate_pixels &&
                          std::fabs(value[0] / candidate[0] - 1) < 0.05 && std::fabs(value[1] / candidate[1] - 1) < 0.05;
        agree = same ? agree + 1 : 1;
        if (!same) { candidate[0] = value[0]; candidate[1] = value[1]; candidate_pixels = pixels; }
        // Compared in uv units: the same scale can come out as "render pixels" in one window and as a
        // slightly different custom value in the next; only a real change (> 5%) relocks, or an exact
        // render-pixel match replacing a custom value.
        const double uv_new[2] = {pixels ? value[0] / render_w : value[0], pixels ? value[1] / render_h : value[1]};
        const double uv_old[2] = {pixel_units ? locked[0] / render_w : locked[0], pixel_units ? locked[1] / render_h : locked[1]};
        const bool differs = !valid || (pixels && !pixel_units) || std::fabs(uv_new[0] / uv_old[0] - 1) > 0.05 ||
                             std::fabs(uv_new[1] / uv_old[1] - 1) > 0.05;
        if (differs && agree >= (valid ? 10 : 3)) {
            locked[0] = candidate[0]; locked[1] = candidate[1]; pixel_units = candidate_pixels; valid = true;
            return true;
        }
        return false;
    }
    double scale(int axis, double render_size) const { return pixel_units ? locked[axis] / render_size : locked[axis]; }
};

// The camera search on a thread of its own, one pair of frames at a time: they go together, so a frame it is busy for costs nothing but that frame.
struct CameraSearchWorker {
    std::atomic<bool> busy{false};
    std::vector<CameraSearch::Point> points;
    std::vector<MatrixCandidate> before2, before, now;
    double w = 1, h = 1;
    CameraSearch search;
    std::atomic<std::uint32_t> places[CameraSearch::kPlaces] = {};
    std::atomic<bool> turned{false}, ahead{false};
    std::atomic<int> held_state{0};
    std::atomic<bool> forget{false};  // (set on a change of source: what was learned is dropped before the next judgement)
    HANDLE wake = nullptr;
    void start() {
        busy.store(true, std::memory_order_release);
        if (!wake) {
            wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            std::thread([this] {
                for (;;) {
                    WaitForSingleObject(wake, INFINITE);
                    if (forget.exchange(false, std::memory_order_acq_rel)) search = CameraSearch{};
                    search.judge(before2, before, now, points, w, h);
                    const auto best = search.places();
                    turned.store(search.depth_turned(), std::memory_order_release);
                    ahead.store(search.ahead(), std::memory_order_release);
                    held_state.store(search.held_state(), std::memory_order_release);
                    for (std::size_t k = 0; k < CameraSearch::kPlaces; ++k) places[k].store(k < best.size() ? best[k] : 0, std::memory_order_release);
                    if (search.judged() % 300 == 0) {
                        const CameraSearch::Seen s = search.seen();
                        logf("camera search: %d pairs of frames judged, %zu places win%s; of the last %d: a frame's best value %.2f (median), %d reached %.2f; places in both frames %.0f, pairs tried %.0f (medians); this frame's values better than the frame before's by %+.2f (summed), wins this frame's %lld, the frame before's %lld",
                             search.judged(), best.size(), search.ahead() ? " (values a frame ahead)" : "", s.frames, s.top, s.winning, CameraSearch::kWin, s.paired, s.tried, search.lead(), search.wins(0), search.wins(1));
                    }
                    busy.store(false, std::memory_order_release);
                }
            }).detach();
        }
        SetEvent(wake);
    }
};

CameraBasis to_basis(const Camera& c) {
    auto v = [](const float* f) { return Vec3{f[0], f[1], f[2]}; };
    return {v(c.pos), normalize(v(c.right)), normalize(v(c.up)), normalize(v(c.fwd))};
}

void load_profile() {
    std::ifstream in(g_app.profile_path);
    AxisParams p[2];
    int version = 0;
    if (in >> version && version >= 2 && version <= 4 &&
        in >> p[0].gain >> p[0].tau >> p[0].delay >> p[1].gain >> p[1].tau >> p[1].delay) {
        if (version >= 3 && !(in >> p[0].stick_gain >> p[0].stick_power >> p[1].stick_gain >> p[1].stick_power))
            p[0].stick_gain = p[1].stick_gain = 0, p[0].stick_power = p[1].stick_power = 1;
        // (the fit's quality: older profiles have none and count as unproven - any good fit replaces them)
        if (version >= 4 && !(in >> p[0].quality >> p[1].quality)) p[0].quality = p[1].quality = 0;
        p[0].fitted = p[1].fitted = true;
        g_app.model.seed(p[0], p[1]);
        logf("profile loaded: yaw gain %.4g tau %.0f ms, pitch gain %.4g tau %.0f ms", p[0].gain, p[0].tau * 1000, p[1].gain, p[1].tau * 1000);
    }
}
void save_profile() {
    const auto &x = g_app.model.params(0), &y = g_app.model.params(1);
    if (!x.fitted && !y.fitted) return;
    // (a model that explains the camera poorly is not saved: the last good one stays - see kMinFitQuality)
    if (x.quality < kMinFitQuality || y.quality < kMinFitQuality) return;
    std::ostringstream out;
    out << 4 << ' ' << x.gain << ' ' << x.tau << ' ' << x.delay << ' ' << y.gain << ' ' << y.tau << ' ' << y.delay << ' '
        << x.stick_gain << ' ' << x.stick_power << ' ' << y.stick_gain << ' ' << y.stick_power << ' ' << x.quality << ' ' << y.quality << '\n';
    g_files.replace(g_app.profile_path, out.str());  // (written by the file thread: see FileWriter)
}

// Predicts vblanks from DXGI frame statistics of our own swapchain (the display it is shown on).
struct VblankClock {
    std::int64_t ref_qpc = 0;
    UINT ref_count = 0;
    double period = 0;  // QPC ticks per refresh
    // The display's refresh rate from its current mode (set_display_hz): the period is that, exactly, and our
    // presents only tell when the refreshes happen. (Measured from the presents alone, a first estimate taken
    // from stale statistics could lock the period to a wrong rate until the next pause.)
    double display_period = 0;
    void set_display_hz(double hz) {
        const double p = hz > 1.0 ? double(g_qpc_frequency) / hz : 0.0;
        if (p > 0 && (display_period <= 0 || std::fabs(p / display_period - 1.0) > 1e-4)) period = p;
        display_period = p;
    }
    void update(const Renderer::PresentStats& st) {
        if (st.hr != S_OK || !st.sync_qpc || !st.sync_refresh) return;
        if (display_period > 0) {
            period = display_period;
            ref_qpc = st.sync_qpc; ref_count = st.sync_refresh;  // (a real refresh time: the phase)
            return;
        }
        if (!ref_qpc || st.sync_refresh < ref_count) { ref_qpc = st.sync_qpc; ref_count = st.sync_refresh; return; }
        const UINT refreshes = st.sync_refresh - ref_count;
        if (refreshes >= 60) {  // measure over >= half a second, then move the reference forward
            const double p = double(st.sync_qpc - ref_qpc) / double(refreshes);
            // Stale statistics (e.g. while the window was hidden) can pair an old timestamp with a new
            // refresh count: ignore measurements that disagree with the estimate by more than 2%.
            if (p > 0 && p < 0.1 * g_qpc_frequency && (period <= 0 || std::fabs(p / period - 1.0) < 0.02))
                period = period > 0 ? period + (p - period) * 0.2 : p;
            ref_qpc = st.sync_qpc; ref_count = st.sync_refresh;
        } else if (period <= 0 && refreshes >= 2) {
            period = double(st.sync_qpc - ref_qpc) / double(refreshes);
        }
    }
    bool valid() const { return ref_qpc && period > 0; }
    std::int64_t next_after(std::int64_t t) const {
        const double k = std::ceil(double(t - ref_qpc) / period);
        return ref_qpc + static_cast<std::int64_t>(k * period);
    }
};

// Sleeps until an absolute QPC time with a high-resolution waitable timer (+ short spin).
// One timer per thread: a timer shared between threads is re-armed by each caller, waking the others early or
// late (the render thread's refresh schedule must not depend on any other thread's waits). precise: the last
// 0.5 ms spun (the render thread's pacing); other threads just wait.
void sleep_until(std::int64_t target, bool precise = true) {
    static thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const std::int64_t spin = precise ? g_qpc_frequency / 2000 : 0;
    const std::int64_t now = qpc_now();
    if (target - now > spin && timer) {
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>(double(target - now - spin) * 1e7 / double(g_qpc_frequency));
        if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 100);
    }
    if (precise) while (qpc_now() < target) YieldProcessor();
}

// Controller: the right stick of the first connected XInput pad, every 4 ms, into the camera model (the stick
// sets a turn rate, learned from the game's own camera as the mouse gain is - also while the option is off,
// so that switching it on applies at once). Its own thread: XInput calls can take a while.
void controller_thread() {
    int pad = -1;
    double next_scan = 0, last_x = 2, last_y = 2;
    while (g_app.running) {
        const double now = now_seconds();
        if (pad < 0 && now >= next_scan) {
            next_scan = now + 2.0;  // (looking for a pad on empty slots is slow: every 2 s)
            for (DWORD i = 0; i < XUSER_MAX_COUNT && pad < 0; ++i) {
                XINPUT_STATE state{};
                if (XInputGetState(i, &state) == ERROR_SUCCESS) pad = static_cast<int>(i);
            }
            if (pad >= 0) { logf("controller connected (XInput pad %d)", pad); g_app.controller = true; }
        }
        if (pad >= 0) {
            XINPUT_STATE state{};
            if (XInputGetState(static_cast<DWORD>(pad), &state) != ERROR_SUCCESS) {
                logf("controller disconnected");
                pad = -1; g_app.controller = false;
                g_app.model.stick.add(now, 0, 0);
            } else {
                // Radial dead zone (XInput's recommended size), rescaled so that deflection starts at 0 past it.
                double x = std::clamp(state.Gamepad.sThumbRX / 32767.0, -1.0, 1.0), y = std::clamp(state.Gamepad.sThumbRY / 32767.0, -1.0, 1.0);
                const double magnitude = std::hypot(x, y), dead = XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE / 32767.0;
                if (magnitude <= dead) x = y = 0;
                else { const double scale = std::min(1.0, (magnitude - dead) / (1.0 - dead)) / magnitude; x *= scale; y *= scale; }
                x = std::round(x * 1000.0) / 1000.0; y = std::round(y * 1000.0) / 1000.0;
                // (not while the ReShade menu is open: the game's camera does not move then)
                if (g_app.shared && g_app.shared->overlay_open) x = y = 0;
                g_app.model.stick.add(now, x, y);
                if ((x != last_x || y != last_y) && rec(g_app.csv_stick)) wr(g_app.csv_stick, "%lld,%.3f,%.3f\n", static_cast<long long>(qpc_now()), x, y);
                last_x = x; last_y = y;
            }
        }
        sleep_until(qpc_now() + g_qpc_frequency / 250, false);
    }
}

// GPU scheduler priority class for the whole process, from the UI (applied live).
std::uint32_t g_applied_priority = 0xFFFFFFFF;
void apply_gpu_priority(std::uint32_t setting) {
    if (setting == g_applied_priority) return;
    // (inside the game too, and the game's own work with it - the class is the process's: on its queue priority alone
    // the warp's presents missed their refresh, two refreshes apart half the time while turning - Cyberpunk 2077,
    // 2026-10-27: 60 pictures a second on screen of the 120 drawn)
    g_applied_priority = setting;
    if (g_app.shadow) { std::snprintf(g_gpu_priority, sizeof(g_gpu_priority), "%s", "the game's (shadow intake)"); return; }
    if (g_app.game_intake) { std::snprintf(g_gpu_priority, sizeof(g_gpu_priority), "%s", "the game's (its own queue)"); return; }
    using SetClassFn = LONG(APIENTRY*)(HANDLE, int);
    auto fn = reinterpret_cast<SetClassFn>(GetProcAddress(GetModuleHandleW(L"gdi32.dll"), "D3DKMTSetProcessSchedulingPriorityClass"));
    const int wanted = setting == 1 ? 4 : setting == 2 ? 2 : 5;  // D3DKMT class: 2 normal, 4 high, 5 realtime
    const char* result = "unavailable";
    if (fn) {
        if (fn(GetCurrentProcess(), wanted) == 0) result = wanted == 5 ? "realtime" : wanted == 4 ? "high" : "normal";
        else if (fn(GetCurrentProcess(), 4) == 0) result = "high (fallback)";
        else result = "normal (refused)";
    }
    logf("GPU scheduling priority class: %s", result);
    std::snprintf(g_gpu_priority, sizeof(g_gpu_priority), "%s", result);
}

// Hardware-accelerated GPU scheduling actually active on this adapter (not just the setting, which only
// applies after a reboot): 2 on, 1 off, 0 unknown. Without it the realtime priority cannot preempt the
// game's GPU work well and output falls below the refresh rate.
std::uint32_t hardware_scheduling(const LUID& adapter) {
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    auto open = reinterpret_cast<PFND3DKMT_OPENADAPTERFROMLUID>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid"));
    auto query = reinterpret_cast<PFND3DKMT_QUERYADAPTERINFO>(GetProcAddress(gdi, "D3DKMTQueryAdapterInfo"));
    auto close = reinterpret_cast<PFND3DKMT_CLOSEADAPTER>(GetProcAddress(gdi, "D3DKMTCloseAdapter"));
    if (!open || !query || !close) return 0;
    D3DKMT_OPENADAPTERFROMLUID opened{};
    opened.AdapterLuid = adapter;
    if (open(&opened) != 0) return 0;
    D3DKMT_WDDM_2_7_CAPS caps{};
    D3DKMT_QUERYADAPTERINFO info{};
    info.hAdapter = opened.hAdapter;
    info.Type = KMTQAITYPE_WDDM_2_7_CAPS;
    info.pPrivateDriverData = &caps;
    info.PrivateDriverDataSize = sizeof(caps);
    const LONG result = query(&info);
    D3DKMT_CLOSEADAPTER closing{};
    closing.hAdapter = opened.hAdapter;
    close(&closing);
    if (result != 0) return 0;
    return caps.HwSchEnabled ? 2u : 1u;
}

void render_thread() {
    auto& sh = *g_app.shared;
    OutputEffects fx;  // (before the renderer: it outlives it - see Renderer::set_output_effects)
    Renderer renderer;
    std::string error;
    const std::uint32_t w = sh.backbuffer_width, h = sh.backbuffer_height;
    Renderer::set_shader_cache((g_app.data_dir / L"shadercache").wstring());
    if (g_app.device) renderer.use_device(g_app.device);
    if (g_app.game_intake) renderer.set_intake_direct(true);  // (the intake's lists run on the game's graphics queue)
    if (g_app.game_intake && GetEnvironmentVariableW(L"FW_INTAKE_AT_PRESENT", nullptr, 0)) {
        renderer.set_intake_at_present(true);
        logf("the intake in the game: its work sent at the game's present (development: IntakeAtPresent)");
    }
    struct PresentRenderer {  // (the game's present may send this renderer's kept intake while it lives - see App::present_renderer)
        Renderer* r;
        explicit PresentRenderer(Renderer* r) : r(r) { if (g_app.game_intake) { std::lock_guard<std::mutex> l(g_app.present_mutex); g_app.present_renderer = r; } }
        ~PresentRenderer() { std::lock_guard<std::mutex> l(g_app.present_mutex); if (g_app.present_renderer == r) g_app.present_renderer = nullptr; }
    } present_renderer(&renderer);
    if (!renderer.init(sh.adapter, g_app.overlay, w, h, static_cast<DXGI_FORMAT>(sh.backbuffer_format), sh.color_space, error)) {
        set_status("Renderer init failed: %s", error.c_str()); logf("renderer init failed: %s", error.c_str());
        g_app.start_failed = true;
        g_app.running = false; PostMessageW(g_app.overlay, WM_CLOSE, 0, 0); return;
    }
    logf("renderer ready %ux%u, queue priority %s; %s", w, h, renderer.queue_priority(), renderer.shader_report().c_str());
    // The game's ReShade effects on the picture (Settings::reshade_on_output, output_effects.hpp) - as the setting is at the start; not
    // inside the game (its own ReShade is there).
    std::uint32_t fx_state = 0;
    LONG fx_serial = sh.reshade_preset_serial;
    if (sh.settings.reshade_on_output && !g_app.in_process && !g_app.shadow) {
        if (fx.load(g_app.base_dir.wstring()) && renderer.set_output_effects(&fx)) {
            fx_state = 2;
            logf("ReShade effects on the picture: the game's ReShade started on the presenter's swap chain (drawn while the game has effects on)");
        } else {
            fx_state = 1;
            logf("ReShade effects on the picture: not available - %s", fx.note().c_str());
        }
        std::snprintf(sh.presenter.reshade_note, sizeof(sh.presenter.reshade_note), "%s", fx.note().c_str());
    }
    sh.presenter.reshade_state = fx_state;
    bool fx_drawing = false;
    {
        // (development: the claims reused across the refreshes of one game frame - FW_CLAIMS_REUSE, from the add-on's
        // ClaimsReuse; see Renderer::set_claims_reuse)
        wchar_t reuse[4]{};
        const bool claims_reuse = GetEnvironmentVariableW(L"FW_CLAIMS_REUSE", reuse, 4) && reuse[0] == L'1';
        renderer.set_claims_reuse(claims_reuse);
        if (claims_reuse) logf("the warp's claims reused across the refreshes of a game frame (development: ClaimsReuse)");
        wchar_t smooth[4]{};
        const bool mask_smooth = GetEnvironmentVariableW(L"FW_MASK_SMOOTH", smooth, 4) && smooth[0] == L'1';
        renderer.set_mask_smooth(mask_smooth);
        wchar_t beside[4]{};
        const bool claims_beside = GetEnvironmentVariableW(L"FW_CLAIMS_BESIDE", beside, 4) && beside[0] == L'1';
        renderer.set_claims_beside_held(claims_beside);
        wchar_t moved[4]{};
        const int beside_moved = GetEnvironmentVariableW(L"FW_BESIDE_MOVED", moved, 4) ? (moved[0] >= L'1' && moved[0] <= L'4' ? int(moved[0] - L'0') : 0) : 0;
        renderer.set_beside_moved(beside_moved);
        if (beside_moved) logf("beside held characters the claim rule only once a pixel moved %s rendered pixel%s%s (development: BesideMoved=%d)", beside_moved == 2 ? "half a" : "a",
                                  beside_moved >= 3 ? "; held pixels' last output pixels as the frame" : "",
                                  beside_moved >= 4 ? "; the memory not behind the surfaces around a gap" : "", beside_moved);
        wchar_t two[4]{};
        const bool mem_two = GetEnvironmentVariableW(L"FW_MEM_TWO", two, 4) && two[0] == L'1';
        renderer.set_mem_two(mem_two);
        if (mem_two) logf("the background memory in two layers: the nearest scenery seen and the farther behind it (development: MemoryTwoLayers)");
        // (CarriedFree, MemoryPositions, AttachedEstimated: dev switches the synthetic scenes rate better since 2026-10-29 - see
        // Renderer::set_carried_free, set_mem_pos, set_attached_estimated)
        const auto env_on = [](const wchar_t* name) { wchar_t v[4]{}; return GetEnvironmentVariableW(name, v, 4) && v[0] == L'1'; };
        // (the continuous warp, on by default: ContinuousWarp=0 - FW_TETHER=0 - holds the character/weapon the old way)
        { wchar_t v[4]{}; const bool off = GetEnvironmentVariableW(L"FW_TETHER", v, 4) && v[0] == L'0'; renderer.set_tether(!off); g_tether_env = !off;
          logf(off ? "continuous warp off: the character/weapon held the old way (ContinuousWarp=0)" : "continuous warp: nothing held but the HUD, no gaps"); }
        { wchar_t v[4]{}; g_speed_env = !(GetEnvironmentVariableW(L"FW_TETHER_SPEED", v, 4) && v[0] == L'0'); renderer.set_tether_by_speed(g_speed_env);
          if (!g_speed_env) logf("the continuous warp's blocks by the render size alone, not by the picture's speed (development: FieldBlocksBySpeed=0)"); }
        {  // (development, TetherLimit / TetherWidth - FW_TETHER_L / FW_TETHER_W, a digit each: see Renderer::set_tether_limit)
            wchar_t l[4]{}, w[4]{}, dt[4]{};
            const int lq = GetEnvironmentVariableW(L"FW_TETHER_L", l, 4) && l[0] >= L'1' && l[0] <= L'9' ? int(l[0] - L'0') : 0;
            const int wq = GetEnvironmentVariableW(L"FW_TETHER_W", w, 4) && w[0] >= L'1' && w[0] <= L'9' ? int(w[0] - L'0') : 0;
            const int dq = GetEnvironmentVariableW(L"FW_TETHER_D", dt, 4) && dt[0] >= L'1' && dt[0] <= L'9' ? int(dt[0] - L'0') : 0;
            renderer.set_tether_limit(lq, wq, dq);
            wchar_t tf[4]{};  // (FW_TETHER_FILL=0..6: the no-stretch test's gap fill unless the panel picks one - see Renderer::set_tether_fill)
            if (GetEnvironmentVariableW(L"FW_TETHER_FILL", tf, 4) && tf[0] >= L'0' && tf[0] <= L'8') {
                g_fill_env = int(tf[0] - L'0');
                renderer.set_tether_fill(g_fill_env);
                logf("the no-stretch test's gap fill %d (development: FW_TETHER_FILL)", g_fill_env);
            }
            wchar_t to[4]{};  // (FW_TETHER_OUTLINE=0..3: the outline it keeps - see Renderer::set_tether_outline)
            if (GetEnvironmentVariableW(L"FW_TETHER_OUTLINE", to, 4) && to[0] >= L'0' && to[0] <= L'3') {
                g_outline_env = int(to[0] - L'0');
                renderer.set_tether_outline(g_outline_env);
                logf("the no-stretch test's outline %d (development: FW_TETHER_OUTLINE)", g_outline_env);
            }
            if (lq || wq || dq) logf("the continuous warp's stretch limit %.2f px a px, band width cap %d px at 1080p, flat areas up to %dx (development: TetherLimit=%d, TetherWidth=%d, TetherDetail=%d)",
                               lq ? 0.25 * lq : 0.5, wq * 16, 1 + dq, lq, wq, dq);
        }
        g_flow_light_env = env_on(L"FW_FLOW_LIGHT");
        renderer.set_flow_light(g_flow_light_env);
        if (g_flow_light_env) logf("XPAR's own motion estimate with fewer refinements (development: FlowLight)");
        if (env_on(L"FW_LAYER_MOTION")) { renderer.set_layer_check_motion(true); logf("the game's HUD layer checked by the scenery's motion where there is no upscaler output (development: LayerCheckMotion)"); }
        {   // (CameraScenery, on unless =0 - FW_CAMERA_SCENERY)
            wchar_t v[4]{};
            const bool off = GetEnvironmentVariableW(L"FW_CAMERA_SCENERY", v, 4) && v[0] == L'0';
            renderer.set_camera_scenery(!off);
            if (off) logf("with XPAR's own motion estimate, the scenery's motion not from the camera found (development: CameraScenery=0)");
        }
        if (env_on(L"FW_CARRIED_FREE")) { renderer.set_carried_free(true); logf("carried pixels not held by the warp (development: CarriedFree)"); }
        if (env_on(L"FW_MEM_POS")) { renderer.set_mem_pos(true); logf("the background memory carried with its own positions (development: MemoryPositions)"); }
        if (env_on(L"FW_ATT_ABS")) { renderer.set_att_absolute(true); logf("the attached rule by the share a spot takes (development: AttachedAbsolute)"); }
        if (env_on(L"FW_TESTBENCH")) { g_bench.on = true; logf("test bench on: every refresh handed to the XPAR test game's scorer (development: TestBench)"); }
        if (env_on(L"FW_ALWAYS_WARP")) { g_always_warp = true; logf("every refresh warped and presented, also with nothing moved and with the ReShade overlay open (development: AlwaysWarp)"); }
        if (env_on(L"FW_DITHER_NO_BAND")) { renderer.set_edge_dither_band(false); logf("dithered screen edges without their band inside the picture (development: EdgeDitherNoBand)"); }
        if (env_on(L"FW_DITHER_HOLES")) { renderer.set_dither_holes(true); logf("what no frame has dithered (development: DitherHoles)"); }
        if (env_on(L"FW_ATT_EST")) { renderer.set_attached_estimated(true); logf("the attached rule with XPAR's own motion estimate too (development: AttachedEstimated)"); }
        if (claims_beside) logf("beside held characters and weapons the scenery claims as anywhere (development: ClaimsBesideHeld)");
        if (mask_smooth) logf("the no-warp mask's boundaries smoothed (development: MaskSmooth)");
    }
    VramMonitor vram;
    vram.init(sh.adapter);
    vram.poll(now_seconds(), "start");
    MemoryGuard memory_guard;
    Latewarp12 latewarp;
    if (g_app.in_process) logf("in the game's process on its device: latewarp not used");  // (the game's own NGX)
    else if (!latewarp.initialize(renderer.device(), g_app.base_dir, g_app.data_dir / L"logs"))
        logf("latewarp unavailable: %s", latewarp.status().c_str());
    else
        logf("latewarp ready");

    struct Held { int slot; std::uint64_t release_value; };
    std::vector<Held> held;
    IngestedSource source;
    Camera source_camera{};
    CameraBasis source_basis{};
    double source_time = 0;
    FrameClock frame_clock;
    std::uint64_t source_frame = 0;
    std::uint64_t memory_frame = 0;  // game frame the background memory was last updated with
    bool first_eval = false;
    // With split queues a frame taken in becomes the source the warp uses only once the GPU has finished
    // it (Renderer::show_intake): until then the warp keeps the previous one, textures and camera together.
    struct Incoming { IngestedSource s; Camera cam{}; CameraBasis basis{}; bool masked = false; } incoming;
    std::uint32_t last_reset = sh.settings.reset_calibration;
    double stat_start = now_seconds(), last_profile_save = stat_start;
    std::uint32_t stat_frames = 0, stat_sources = 0;
    VblankClock vblank;
    std::int64_t wake_qpc = 0;
    std::int64_t last_target_vblank = 0;
    bool pacing_paused = false;
    bool device_loss_logged = false;
    MotionVectorScale mv_scale;
    bool dump_requested = false;
    int dump_stage = 0;              // Ctrl+Shift+D: 1, 2 = frames kept so far; written on the game frame after dump_after
    std::uint64_t dump_after = 0;
    struct DumpFrame { std::uint64_t frame = 0; double time = 0; Camera cam{}; IngestedSource s; double mv[2] = {}; bool mv_valid = false; };
    DumpFrame dump_frames[3];        // (oldest first)
    std::deque<std::pair<std::uint64_t, double>> frame_times;  // game frame -> its time (source_time), recent ones
    std::uint64_t shown_frame = 0;   // the game frame the warp shows (with split queues: after the one taken in last)
    double shown_since = 0;          // ...since when (moving objects: their own clock)
    bool source_has_sim = false;     // (the frame says when it was simulated, not only when it was presented)
    double last_generated = -1e9;    // when a frame last came with generated images
    bool was_enabled = false;        // ("Enable reprojection", for the frame generation message)
    double last_pause_log = 0;
    // The picture presented last, when it was a frame shown as it is (0: anything else): the same again is
    // not drawn (see skip_frame).
    std::uint64_t as_is_frame = 0;
    std::uint32_t as_is_w = 0, as_is_h = 0;
    bool presented_last = true, paced_last = false;
    double enabled_since = 0;
    bool generation_logged = false;
    CameraCheck camera_check;        // the game's own camera against its motion vectors
    int poor_estimate_windows = 0;   // ...and, once it was found unusable, whether the estimate does any better
    bool have_source_kind = false, source_was_estimated = false, source_motion_estimated = false;
    // Turns predicted around the measured orbit pivot (PoseModel::orbit), automatically, while the camera is the game's own - handed over, or
    // found in its buffers by the camera search and agreeing within the last half second (a stopgap span; flipping per frame would switch the
    // pivot on and off) - and, within PoseModel, only while the turns agree on one pivot. Estimated cameras: never - the pivot wandered.
    // Never on Vulkan games (the user, 2026-11-06): Enshrouded's character juddered in turns with the pivot on whatever was tried that day -
    // its camera exact, a gate on the pivot's miss against the cost of holding the character (the pivot 0.01% off and it still juddered) -
    // as it had before orbit went off by default on 2026-10-22.
    // OFF in every game since 2.2 (the user, 2026-11-06, after all seven games): Dark Souls looked pristine without it - with it the
    // camera's distance changes and the character judders when the pivot is wrong. kMeasuredOrbit = true restores the rule above.
    constexpr bool kMeasuredOrbit = false;
    double game_camera_t = -1.0;
    auto measured_orbit = [&]() { return kMeasuredOrbit && !sh.game_vulkan && have_source_kind && game_camera_t >= 0.0 && now_seconds() - game_camera_t < 0.5; };
    double last_usage_log = 0;
    bool game_has_hud_layers = false, mask_logged = false, source_masked = false, hudless_hud_logged = false, reticles_logged = false;
    bool layer_hud_logged = false;
    std::uint32_t hud_source_counts[8] = {}, hud_source_frames = 0, hud_with_ui = 0, hud_with_hudless = 0;
    CameraEstimator estimator;
    MotionSearch motion_search;      // the game's own motion vectors among its render targets
    std::vector<MotionSearch::Sample> search_samples;
    LONG motion_restarts_seen = 0;
    int search_frames = 0;           // (game frames of the motion search without a find)
    int overlay_settle = 0;          // (game frames after the ReShade menu closed that are not learned from yet - see take_in_finish)
    float handed_mv[2] = {0, 0};     // (the intake in the game: the motion vectors' scale of the set shown - for the panel)
    bool handed_mv_valid = false;
    bool scale_from_search = false;  // (the motion scale is the search's)
    // Whether the estimated camera can be learned from: the frame itself was explained, and so were most of the last 60.
    std::deque<bool> estimate_rejects;
    bool estimate_trusted = true, estimate_was_trusted = true;
    bool estimator_logged = false, fov_logged = false;
    bool fsr_logged = false;
    int logged_fov_mode = 0;
    double estimator_ms_sum = 0, flush_ms_sum = 0;
    int estimator_runs = 0, mask_builds = 0;
    std::vector<float> raw_samples;
    double intake_wait_ms = 0;  // how long the refresh loop had to wait for motion samples (camera estimation)
    double intake_cpu_ms = 0;   // CPU time of the first step of the frame being taken in
    // A game frame taken in over two steps (see take_in_start / take_in_finish below).
    struct Intake { int slot = -1; IngestedSource s; bool sampled = false; };
    Intake intake;
    std::uint64_t intake_fence = 0;  // submission carrying the motion samples of the frame in `intake`
    std::vector<MotionSample> motion_samples;
    CameraSearchWorker camera_worker;
    // (on by default since 2.2: off only when CameraUse=0 passes "0")
    const bool camera_use = [] { wchar_t v[4] = {}; return !(GetEnvironmentVariableW(L"FW_CAMERA_USE", v, 4) && v[0] == L'0'); }();
    // (the intake between the warps, on unless IntakeBetweenWarps=0 passes "0" - see Renderer::set_intake_gate)
    renderer.set_intake_gate([] { wchar_t v[4] = {}; return !(GetEnvironmentVariableW(L"FW_INTAKE_GATE", v, 4) && v[0] == L'0'); }());
    if (g_app.game_intake) renderer.set_intake_gate(false);  // (the intake in the game: no warps here to fit between - see App::game_intake)
    logf("intake between the warps: %s", renderer.intake_gate() ? "on" : "off (IntakeBetweenWarps=0)");
    const bool camera_dump = GetEnvironmentVariableW(L"FW_CAMERA_DUMP", nullptr, 0) != 0;
    bool camera_dumped = false;
    std::vector<std::uint8_t> camera_bytes;
    std::vector<MatrixCandidate> camera_previous;  // (last frame's)
    std::vector<MatrixCandidate> camera_previous2;  // (the frame's before that, when the frames follow: for values a frame ahead - CameraSearch::judge)
    std::vector<MatrixCandidate> camera_cur;  // (the values that came with this frame)
    std::uint64_t camera_last_frame = 0, camera_used = 0, camera_used_before = 0, camera_moving = 0, camera_none = 0, camera_capped = 0, camera_used_ahead = 0;
    std::map<std::uint32_t, int> camera_from;  // (the places the used frames came from, for the log)
    bool camera_found = false, camera_have_last = false;
    bool camera_followed_now = false;  // (this frame's camera is the game's own, found: the scenery's motion can come from it - Renderer::fill_from_camera)
    // (this frame's held camera agrees with the motion - also on a frame that does not move, where it is not followed: what keeps
    // measured_orbit on. By camera_followed_now alone it went off after half a second without turning, and each turn then began
    // without the pivot and took it up a frame or two in: Enshrouded on the ReShade feed, the orbit 0 <-> ~300 every few seconds)
    bool camera_agrees_now = false;
    MatrixCandidate camera_last{};  // (the value the camera was found in last frame)
    std::vector<float> camera_errors_now;
    CameraSearch::Motion camera_motion{};
    double camera_ms_sum = 0;
    std::uint64_t camera_followed = 0;
    // (CameraUse=1: whether the camera in use agreed with the last frame that moved - 1 yes, 2 no, 0 not known. What tells the add-on to search whole frames: the search's own
    // score of the place held fell under kWin on 100-210 frames of 300 in Enshrouded, against motion estimated from the pictures, while the camera used agreed on 282 of 300 -
    // a whole frame searched each time at 4-6.5 ms in the hooks, for nothing)
    LONG camera_use_state = 0;
    std::vector<CameraSearch::Point> camera_points, camera_some;
    std::vector<float> camera_errors;
    double intake_ms = 4.0;  // how long taking in a new game frame takes (GPU span, smoothed)
    // Frame generation detection: presented images vs rendered frames per half-second window.
    bool frame_generation = false;
    int fg_votes = 0;
    LONG fg_presents = 0, fg_frames = 0, fg_calls = 0;
    std::int64_t fg_window_start = 0;
    // The frame counter's "WITH FG:" row (the game's frames a second plus these): the images the game's frame generation
    // makes a second, per window - the larger of
    // the presents beyond the rendered frames and the frames times the images the game makes for each (per_frame of a frame
    // taken in, kept 1 s; where ReShade sees only the rendered frames' presents). Not known (blank): neither gives any.
    std::uint32_t fg_per_frame = 0;
    double fg_per_frame_t = -1e9, fg_gen_per_s = 0;
    bool fg_gen_known = false;
    std::uint64_t waiting_frame = 0;  // newest game frame seen while waiting for a refresh, and since when
    std::int64_t waiting_since = 0;
    std::uint64_t intakes = 0;
    // Where the refresh loop is held (per status window, and per 5 s for the log): the swapchain wait (the GPU
    // still busy with earlier refreshes) and the Present call (a frame rate cap of the graphics driver holds
    // the presents there). Output well below the refresh rate with the presents held: a cap from outside.
    double swap_wait_ms = 0, present_call_ms = 0, log_swap_wait_ms = 0, log_present_call_ms = 0, log_present_call_max = 0;
    // Latency breakdown: per present, the displayed camera's time and the present's time (by present count), matched
    // with the swapchain's statistics (the refresh that showed it); medians over 5 s.
    struct ShownPresent { UINT count = 0; double present_t = 0, camera_t = 0; bool done = true; std::int64_t target = 0; };
    ShownPresent shown_presents[64];
    std::vector<double> lat_behind, lat_display, lat_age, lat_queued;
    // The XPAR row under the frame counter (Settings::latency_counter; the FT row above it is the game's frame time), per
    // picture shown that was warped and whose time on screen the swap chain's statistics give: the shown camera's age on
    // screen minus what the game's frame alone would take - the game's input to finished frame (PoseModel::latency_median)
    // and the present to the screen (taken the same as XPAR's). That is present_t - camera_t - game latency: the wait before
    // XPAR presents, less how far ahead of the game's frame the camera is shown. Median of the last second, every half
    // second (a picture is presented for the counter when it changes); blank with none.
    struct LatencyRows {
        std::deque<std::array<double, 2>> samples;  // (time, XPAR in ms)
        double next = 0;
        bool known = false;
        float xpar = 0;
        void add(double t, double xpar_ms) {
            samples.push_back({t, xpar_ms});
            while (samples.size() > 2048) samples.pop_front();
        }
        void update(double now) {
            if (now < next) return;
            next = now + 0.5;
            while (!samples.empty() && samples.front()[0] < now - 1.0) samples.pop_front();
            known = !samples.empty();
            if (!known) return;
            std::vector<double> v;
            v.reserve(samples.size());
            for (const auto& e : samples) v.push_back(e[1]);
            std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
            xpar = float(v[v.size() / 2]);
        }
    } latency_rows;
    // Automatic present lead: as late as the warp still makes its refresh. Per warped frame, the time from the
    // planned wake-up to its GPU work finished (ready, a window of them), and the refreshes from its target vblank
    // to the screen: the usual count (the most common of a window) or more (late: missed its refresh).
    // target = p99 of ready + margin; the margin grows with late frames and shrinks slowly while there are none.
    // The lead in use glides towards the target a little each refresh (a jump would move the camera's time by
    // as much in one refresh: a visible hitch).
    struct AutoLead {
        double lead_ms = 3.0, target_ms = 3.0, margin_ms = 0.75;
        std::vector<double> ready;
        int refreshes[8] = {}, matched = 0, late = 0, usual = -1;
        int late_logged = 0, matched_logged = 0, prev_r = -1;
        UINT prev_count = 0, stat_count = 0, stat_refresh = 0;
    } auto_lead;
    struct PlannedFrame { std::int64_t submit = 0, tick = 0; };
    PlannedFrame planned[16];
    int planned_at = 0;
    std::int64_t frame_tick = 0, frame_vblank = 0, timing_seen = 0;
    std::deque<std::pair<double, double>> paced_allowed;  // (Auto latency 6 with even pacing: the allowed times of the last second)
    std::uint64_t log_paced = 0;  // (presents whose turn even pacing made, since the last log line)
    // Auto latency "camera as of now": the time ahead of Auto's camera in use (s).
    double now_ahead = 0;
    // Auto latency 7 (XPAR adds no latency): the shown camera's time against the planned wake-up (s, followed gently), and the
    // wait from the planned wake-up to the present - the XPAR row counts from the present (the last 120 warped presents).
    double zero_offset = 0;
    bool zero_offset_set = false;
    double planned_camera_t = 0;
    std::deque<double> present_waits;
    std::uint32_t log_presents = 0, capped_windows = 0;
    double log_since = now_seconds();

    while (g_app.running) {
        // (the swapchain frees a buffer only after a present: after a refresh with nothing new to show, none
        // to wait for - without pacing, a short sleep instead)
        if (presented_last) {
            const double w0 = now_seconds();
            WaitForSingleObjectEx(renderer.waitable(), 100, FALSE);
            swap_wait_ms += (now_seconds() - w0) * 1000.0;
        }
        else if (!paced_last) sleep_until(qpc_now() + g_qpc_frequency / 1000, !g_app.game_intake);  // (the intake in the game: no spin - see below)
        if (!g_app.running) break;
        if (g_app.shadow) {
            std::memcpy(&sh, g_app.real_shared, sizeof(Shared));
            sh.settings.show_original = 1;
            sh.presenter.pid = static_cast<LONG>(GetCurrentProcessId());
        }
        Settings settings = sh.settings;
        // (the memory guard: what it let go of stays off - see MemoryGuard)
        vram.poll(now_seconds(), nullptr, memory_guard.level > 0);
        // (not inside the game: the budget there is the game's and XPAR's together, and the game's own streaming answers to
        // it - Cyberpunk 2077 at 4K, 2026-10-27: stepped aside at 98%, then the game alone used 7.1-7.5 GB of a 6.9 GB budget
        // and XPAR never came back; stepping aside only made room the game took. Pressure is still logged - see VramMonitor)
        if (!g_app.in_process && memory_guard.update(vram, now_seconds())) {
            if (memory_guard.level >= 1) renderer.release_reticle_layers();
            if (memory_guard.level >= 2) renderer.release_memory();
        }
        if (memory_guard.level >= 1) settings.hold_reticles = 0;
        if (memory_guard.level >= 2) settings.background_memory = 0;
        // (development, the panel's "Feature test" - Settings::dev_features_off: categories switched off over the settings, by
        // what they do in the picture; logged with the GPU time of the time before each change - see apply_feature_test)
        apply_feature_test(settings, renderer);
        const bool memory_aside = memory_guard.level >= 3;
        sh.presenter.memory_guard = static_cast<std::uint32_t>(memory_guard.level);
        apply_gpu_priority(settings.gpu_priority);
        // XPAR frame generation (moving objects at the display rate): an option of the XPAR engine.
        // XPAR's own warp engine (chosen, or Latewarp not available): the one that moves objects and shows the
        // game's generated images.
        auto own_engine_on = [&]() { return settings.warp_engine == 1 || !latewarp.ready(); };
        // Moving objects without frame generation (option): XPAR moves them itself, one game frame late.
        // The game's frame generation is on and its images are not coming with the frames (NVIDIA Latewarp
        // chosen, or a kind of frame generation XPAR does not take): step aside.
        auto generation_aside = [&]() {
            if (!frame_generation) return false;
            if (!own_engine_on()) return true;
            const auto latest = static_cast<std::uint64_t>(sh.latest_ready_frame);
            for (const auto& m : sh.slots)
                if (m.frame_id == latest && m.state != kFree && m.generated) last_generated = std::max(last_generated, now_seconds());
            return now_seconds() - last_generated >= 0.5;
        };
        // Newest published frame whose GPU work is already complete (-1: none).
        auto find_newest = [&]() {
            const std::uint64_t game_done = renderer.game_fence_completed();
            int newest = -1;
            for (int i = 0; i < kSlots; ++i) {
                const auto& m = sh.slots[i];
                if ((m.state == kReady || (g_app.shadow && m.state == kReading)) && m.frame_id > source_frame && m.camera.valid && m.fence_value <= game_done &&
                    (newest < 0 || m.frame_id > sh.slots[newest].frame_id)) newest = i;
            }
            if (newest >= 0 || !source_frame) return newest;
            // Frame numbers that come from the game (Streamline, FSR) can start over, e.g. when it returns to
            // its main menu and recreates the upscaler: a frame rendered after the current one but numbered
            // lower. Follow the game's new count (otherwise the view stays frozen until something resets it).
            for (int i = 0; i < kSlots; ++i) {
                const auto& m = sh.slots[i];
                const std::int64_t q = m.qpc_sim_start ? m.qpc_sim_start : m.qpc_constants;
                if (m.state == kReady && m.frame_id < source_frame && m.camera.valid && m.fence_value <= game_done &&
                    seconds(q) > source_time && (newest < 0 || m.frame_id > sh.slots[newest].frame_id)) newest = i;
            }
            if (newest >= 0) {
                logf("the game's frame numbers started over (%llu after %llu): following them",
                     static_cast<unsigned long long>(sh.slots[newest].frame_id), static_cast<unsigned long long>(source_frame));
                source_frame = 0;
            }
            return newest;
        };
        // Taking in a new game frame, in two steps. take_in_start converts it and, for games without a
        // camera, records the motion samples the camera is estimated from; take_in_finish reads those,
        // estimates the camera, builds the no-warp mask and makes the frame the source. Between refreshes
        // the two steps are separate submissions, so the CPU never waits for the GPU in between.
        auto take_in_start = [&](int newest) {
            if (!g_app.shadow && InterlockedCompareExchange(&sh.slots[newest].state, kReading, kReady) != kReady) return false;
            const SlotMeta& m = sh.slots[newest];
            // The previous frame's colour feeds the learned HUD detector; not needed while the HUD comes from
            // the upscaler's output.
            const bool hud_from_output = settings.hud_from_scene == 1 && m.tex[kScene].valid;  // (combined: 2 needs it)
            // (sight reticles, option: compared with the previous frame too)
            renderer.set_keep_previous_colour((settings.no_warp_mask != 0 && !game_has_hud_layers && !hud_from_output) ||
                                              (settings.hold_reticles != 0 && settings.keep_attached != 0));
            renderer.set_ui_from_hudless(settings.use_ui_tags != 0);
            renderer.set_mem_resolution(settings.memory_resolution);
            intake = {};
            intake.slot = newest;
            const bool wants_samples = m.camera.estimated != 0;
            {  // (the two frames blended - Renderer::set_objects_between 2: only frames with none left out between them)
                static std::uint64_t taken_before = 0;
                renderer.set_frames_consecutive(m.frame_id == taken_before + 1);
                taken_before = m.frame_id;
            }
            intake.s = renderer.ingest(sh, newest, [&](const IngestedSource& early) {
                if (wants_samples && early.has_depth && early.has_motion) intake.sampled = renderer.record_motion_samples(early, 80, 45);
            });
            held.push_back({newest, renderer.intake_submitted() + 1});
            return true;
        };
        auto commit_incoming = [&]() {
            source = incoming.s;
            source_camera = incoming.cam;
            source_basis = incoming.basis;
            source_masked = incoming.masked;
            first_eval = true;
            if (shown_frame != source_frame) shown_since = now_seconds();
            shown_frame = source_frame;
        };
        auto take_in_finish = [&]() {  // true: a valid frame was taken in
            const int newest = intake.slot;
            intake.slot = -1;
            if (newest < 0) return false;
            const SlotMeta& m = sh.slots[newest];
            const IngestedSource s = intake.s;
            const bool sampled = intake.sampled && renderer.read_motion_samples(raw_samples);
            // (the target found is gone: from the start - its candidates are other targets now)
            if (sh.motion_restarts != motion_restarts_seen) {
                motion_restarts_seen = sh.motion_restarts;
                motion_search.reset();
                for (auto& bits : sh.motion_ruled_out) bits = 0;
                logf("the game's motion vectors are gone (a new render target?): searching again");
            }
            // (nothing found for a good while: everything again - a target may have had a bad start, or the game was in a menu then. 3 minutes at 60 fps, a stopgap)
            // (counted also once every target is ruled out - then no candidate is handed over at all, and the count never ran: EDF6's six were
            // ruled out in its first 6 s and never tried again in that session, 2026-11-18)
            const bool any_ruled_out = std::any_of(std::begin(sh.motion_ruled_out), std::end(sh.motion_ruled_out), [](const auto& bits) { return bits != 0; });
            if ((s.motion_candidate || any_ruled_out) && s.valid && !sh.motion_found && ++search_frames > 10800) {
                search_frames = 0;
                motion_search.reset();
                for (auto& bits : sh.motion_ruled_out) bits = 0;
                logf("motion search: nothing found so far, trying every target again");
            }
            // The ReShade menu is drawn on the frames XPAR takes in: nothing is learned from them - the camera model, the motion search -
            // nor from the first frames after it closes, measured against a frame with the menu on it. EDF6 (2026-11-18): the camera
            // estimate turned 150-180 degrees in half a second with the menu open and the stick still, the camera model learned from it
            // and the warp shook until it had learned again.
            const bool overlay_frame = sh.overlay_open != 0 || overlay_settle > 0;
            if (sh.overlay_open) overlay_settle = 3;
            else if (overlay_settle > 0 && s.valid) --overlay_settle;
            // The motion search: this frame's candidate against the motion the picture shows (see motion_search.hpp).
            if (sampled && s.valid && s.motion_candidate && !sh.motion_found && !overlay_frame) {
                constexpr std::size_t kCells = 80 * 45;
                if (raw_samples.size() >= kCells * 8) {
                    search_samples.resize(kCells);
                    for (std::size_t i = 0; i < kCells; ++i) {
                        const float* v = &raw_samples[i * 4];
                        const float* c = &raw_samples[(kCells + i) * 4];
                        auto& q = search_samples[i];
                        q.rx = v[0] * m.camera.mvec_scale[0]; q.ry = v[1] * m.camera.mvec_scale[1]; q.valid = v[3];
                        q.x = float(i % 80); q.y = float(i / 80);
                        for (int k = 0; k < 4; ++k) q.c[k] = c[k];
                    }
                    if (motion_search.add(s.motion_candidate, search_samples)) {
                        const int counted = motion_search.frames(s.motion_candidate);
                        if (counted % MotionSearch::kFramesNeeded == 0) {
                            float q[2], close[2], roughly[2];
                            motion_search.best_so_far(s.motion_candidate, q);
                            motion_search.steadiness(s.motion_candidate, close, roughly);
                            float now = 0, before = 0;
                            motion_search.timing(s.motion_candidate, now, before);
                            const MotionSearch::ClearCensus cc = motion_search.clear_census(s.motion_candidate);
                            logf("motion search: candidate %u, %d moving frames, best channels %.2f and %.2f (%.2f needed), frames near their scale %.2f %.2f, roughly %.2f %.2f, follows this frame %.2f, the one before %.2f%s; one value on most of the picture on %d of %d moving frames, the clear value's share median %.2f, lowest tenth %.2f", s.motion_candidate, counted, q[0], q[1], MotionSearch::kQuality, close[0], close[1], roughly[0], roughly[1], now, before,
                                 !motion_search.partial(s.motion_candidate) ? "" : motion_search.on_top(s.motion_candidate) ? "; cleared where nothing is drawn, best as motion on top of the camera's" : "; cleared where nothing is drawn, best as the whole motion",
                                 cc.majority, cc.moving, cc.median, cc.low);
                        }
                        MotionSearch::Found f = motion_search.decide();
                        // (and a target shown to hold the frame before's motion: not taken, and the turns go to the others - motion_search.hpp)
                        const bool late_target = motion_search.late(s.motion_candidate) && counted >= MotionSearch::kFramesNeeded;
                        if (!f.found && s.motion_candidate < 256 && (late_target || motion_search.ruled_out(s.motion_candidate))) {
                            const std::uint64_t bit = std::uint64_t(1) << (s.motion_candidate % 64);
                            if (late_target && !(sh.motion_ruled_out[s.motion_candidate / 64] & bit)) {
                                float now = 0, before = 0;
                                motion_search.timing(s.motion_candidate, now, before);
                                logf("motion search: candidate %u follows the frame before (%.2f) better than its own (%.2f): a frame late, not used", s.motion_candidate, before, now);
                            } else if (!(sh.motion_ruled_out[s.motion_candidate / 64] & bit)) {
                                float q[2];
                                motion_search.best_so_far(s.motion_candidate, q);
                                logf("motion search: candidate %u ruled out - %d moving frames, best channels %.2f and %.2f (nothing shown: under %.2f, or next to nothing drawn)",
                                     s.motion_candidate, counted, q[0], q[1], MotionSearch::kNothing);
                            }
                            sh.motion_ruled_out[s.motion_candidate / 64] |= bit;
                        }
                        // (vectors on top of the camera's, drawn only on what moves on its own: told, not used - the fill keeps what is drawn as it is,
                        // the camera's motion is not added to it yet. No game seen so far: Dark Souls stores the whole motion)
                        if (f.found && f.partial && !f.full) {
                            if (counted % MotionSearch::kFramesNeeded == 0)
                                logf("motion search: candidate %u would do, drawn only on what moves on its own, its vectors on top of the camera's: not used (not handled yet)", f.candidate);
                            f.found = false;
                        }
                        if (f.found) {
                            const float measured_x = f.scale_x, measured_y = f.scale_y;
                            MotionSearch::to_units(f, s.depth_rect.w, s.depth_rect.h);
                            sh.motion_candidate = f.candidate; sh.motion_channel_x = std::uint32_t(f.channel_x); sh.motion_channel_y = std::uint32_t(f.channel_y);
                            sh.motion_scale_x = f.scale_x; sh.motion_scale_y = f.scale_y; sh.motion_quality = f.quality;
                            sh.motion_partial = f.partial ? 1 : 0; sh.motion_full = f.full ? 1 : 0; sh.motion_clear_x = f.clear_x; sh.motion_clear_y = f.clear_y;
                            InterlockedExchange(&sh.motion_found, 1);
                            logf("the game's own motion vectors found: candidate %u, channels %d and %d, scale %g x %g (measured %g x %g), quality %.2f", f.candidate, f.channel_x, f.channel_y, f.scale_x, f.scale_y, measured_x, measured_y, f.quality);
                            if (f.partial)
                                logf("...drawn only on what moves on its own: %g, %g where nothing is drawn; its vectors %s", f.clear_x, f.clear_y, f.full ? "the whole motion on the screen" : "the motion on top of the camera's");
                        }
                    }
                }
            }
            if (s.valid) {
                // Games without a camera (DLSS without Streamline): estimate it from the motion vectors.
                Camera cam = m.camera;
                // A switch between the game's own camera and one estimated from motion vectors (e.g. the
                // player changed DLSS <-> FSR in a game that sends Streamline data only with DLSS): nothing
                // learned from one carries over to the other except the input calibration.
                // The same between an upscaler's motion vectors and XPAR's own, estimated from the picture (a
                // game whose upscaler starts after its intro): a field of view, a motion vector scale or a HUD
                // learned from the one must not be kept for the other.
                if (have_source_kind && ((cam.estimated != 0) != source_was_estimated || s.motion_estimated != source_motion_estimated)) {
                    g_app.model.reset_history();
                    estimator.reset();
                    mv_scale = MotionVectorScale{};
                    camera_check = CameraCheck{};
                    // (and the camera search's judge: which places win, which way the depth runs and whether the values are a frame
                    // ahead were learned against the other source's motion - DOOM, DLSS then none: never found again, 2026-11-06)
                    camera_worker.forget.store(true, std::memory_order_release);
                    renderer.reset_hud_detection();
                    // (the motion estimated from the picture is not needed with the game's own: its textures go)
                    if (!s.motion_estimated) renderer.release_own_motion();
                    logf("camera source switched to %s", !cam.estimated ? "the game's own camera data" :
                         s.motion_estimated ? "XPAR's own motion vectors (estimated from the picture)" : "the upscaler's motion vectors (estimated)");
                }
                have_source_kind = true; source_was_estimated = cam.estimated != 0; source_motion_estimated = s.motion_estimated;
                if (cam.estimated && s.has_depth && s.has_motion && s.depth_rect.w && s.depth_rect.h) {
                    constexpr std::uint32_t kGridW = 80, kGridH = 45;
                    if (sampled) {
                        const double rw = s.depth_rect.w, rh = s.depth_rect.h;
                        motion_samples.clear();
                        for (std::uint32_t gy = 0; gy < kGridH; ++gy)
                            for (std::uint32_t gx = 0; gx < kGridW; ++gx) {
                                const float* v = &raw_samples[(gy * kGridW + gx) * 4];
                                MotionSample p{};
                                p.x = float((std::floor((gx + 0.5) * rw / kGridW)) + 0.5);
                                p.y = float((std::floor((gy + 0.5) * rh / kGridH)) + 0.5);
                                p.mx = v[0] * m.camera.mvec_scale[0]; p.my = v[1] * m.camera.mvec_scale[1];
                                // near / distance (0 = sky) whichever way round the game stores depth
                                p.depth = m.camera.depth_inverted ? v[2] : 1.0f - v[2];
                                p.valid = (v[3] > 0.5f && std::isfinite(p.mx) && std::isfinite(p.my) && std::fabs(p.mx) < 1e4f) ? 1.0f : 0.0f;
                                motion_samples.push_back(p);
                            }
                        const double t0 = now_seconds();
                        // The camera search (camera_search.hpp). What moved is compared with the motion measured, before CameraUse puts anything in its place: judged against
                        // what it predicts itself, it scored 1.00 whatever it was. On its own thread: over 20 ms a frame in the intake was a shake when running in Cyberpunk.
                        const std::uint32_t camera_all = std::min(m.matrices, kMatrixCandidates);
                        // (CameraDump=2: the objects' matrices come after the camera's values - flags 4 - for the dump alone)
                        std::uint32_t camera_count = camera_all;
                        while (camera_count && (m.matrix[camera_count - 1].flags & 4)) --camera_count;
                        camera_some.clear();
                        for (std::size_t i = 0; i < motion_samples.size(); i += 8) if (motion_samples[i].valid > 0.5f) { const MotionSample& p = motion_samples[i]; camera_some.push_back({p.x, p.y, p.mx, p.my, p.depth}); }
                        std::vector<float> camera_values;
                        for (const auto& p : camera_some) camera_values.push_back(std::hypot(p.mx, p.my));
                        const float camera_size = camera_values.size() >= 32 ? CameraSearch::median(camera_values) : 0.0f;
                        const bool camera_moving_now = camera_size >= CameraSearch::kMovingPx, camera_follows = camera_last_frame && camera_last_frame + 1 == m.frame_id;
                        // (the places that win go back to the add-on, which then reads them every frame: Shared::camera_held)
                        static_assert(CameraSearch::kPlaces == sizeof(sh.camera_held) / sizeof(sh.camera_held[0]));
                        for (std::size_t k = 0; k < CameraSearch::kPlaces; ++k) {
                            const LONG key = static_cast<LONG>(camera_worker.places[k].load(std::memory_order_acquire));
                            if (sh.camera_held[k] != key) InterlockedExchange(&sh.camera_held[k], key);
                        }
                        // (and on a frame that does not move, nothing to search for: the search judges only frames that move. A miss before standing still kept Enshrouded
                        // searching whole frames all through it - 164 of 300)
                        if (const LONG worker = camera_worker.held_state.load(std::memory_order_acquire), state = camera_use && camera_use_state && worker ? (camera_moving_now ? camera_use_state : 1) : worker; sh.camera_held_state != state)
                            InterlockedExchange(&sh.camera_held_state, state);
                        if (camera_count && camera_follows && camera_moving_now && !camera_worker.busy.load(std::memory_order_acquire)) {
                            camera_worker.before2 = camera_previous2;
                            camera_worker.before = camera_previous;
                            camera_worker.now.assign(m.matrix, m.matrix + camera_count);
                            camera_worker.points = camera_some;
                            camera_worker.w = rw; camera_worker.h = rh;
                            camera_worker.start();
                        }
                        // (CameraDump=1: every candidate of each frame and the motion measured, for dev/camera_dump.py: what pairs with what can be tried on it without the game)
                        // (only frames that moved, with the motion to judge by: started at once, the dumps of Cyberpunk and Requiem were their loading and menus,
                        // 320 MB without a point. The last word: 1 when the motion is XPAR's estimate, not the game's vectors)
                        if (camera_dump && camera_all && !camera_dumped && camera_some.size() >= 32 && camera_moving_now) {
                            const std::uint32_t head[4] = {0x4D414358u, camera_all, static_cast<std::uint32_t>(camera_some.size()), s.motion_estimated ? 1u : 0u};
                            const double place[3] = {double(m.frame_id), rw, rh};
                            const auto put = [&](const void* data, std::size_t bytes) { const auto* b = static_cast<const std::uint8_t*>(data); camera_bytes.insert(camera_bytes.end(), b, b + bytes); };
                            put(head, sizeof(head)); put(place, sizeof(place));
                            put(camera_some.data(), camera_some.size() * sizeof(CameraSearch::Point));
                            put(m.matrix, camera_all * sizeof(MatrixCandidate));
                            if (camera_bytes.size() > 320u * 1024 * 1024) {
                                camera_dumped = true;
                                if (FILE* f = _wfsopen((g_app.data_dir / L"logs" / L"camera_dump.bin").c_str(), L"wb", _SH_DENYNO)) { std::fwrite(camera_bytes.data(), 1, camera_bytes.size(), f); std::fclose(f); }
                                logf("camera search: dump written, %zu MB", camera_bytes.size() / (1024 * 1024));
                                std::vector<std::uint8_t>().swap(camera_bytes);
                            }
                        }
                        // A camera found (CameraUse=1): the estimate is given the motion that camera alone makes, not what the pictures or the game's vectors show - the value
                        // that agrees best with the motion measured, this frame's values or the frame before's (CameraSearch::pick), and none if none agrees.
                        camera_cur.assign(m.matrix, m.matrix + camera_count);
                        if (camera_use && !m.camera.reset && camera_follows && (!camera_cur.empty() || !camera_previous.empty()) && camera_some.size() >= 32) {
                            std::uint32_t places[CameraSearch::kPlaces];
                            for (std::size_t k = 0; k < CameraSearch::kPlaces; ++k) places[k] = camera_worker.places[k].load(std::memory_order_acquire);
                            const bool turned = camera_worker.turned.load(std::memory_order_acquire);
                            const std::vector<MatrixCandidate>* const ways[2][2] = {{&camera_cur, &camera_previous}, {&camera_previous, &camera_previous2}};
                            const float limit = std::max(2.0f, 0.25f * camera_size);  // (a stopgap)
                            const CameraSearch::Pick picked = CameraSearch::pick(ways, camera_worker.ahead.load(std::memory_order_acquire), camera_have_last ? &camera_last : nullptr, places,
                                                                                 CameraSearch::kPlaces, turned, camera_some, rw, rh, limit, camera_points, camera_errors_now);
                            const MatrixCandidate* const best = picked.now;
                            const MatrixCandidate* const best_last = picked.last;
                            const float best_error = picked.error;
                            const bool best_ahead = picked.ahead;
                            const int pairs = picked.pairs;
                            const bool agrees = best && best_error <= limit;
                            camera_have_last = agrees;
                            camera_agrees_now = agrees;
                            if (agrees) camera_last = *best;
                            // (followed on frames that move only: on a still one any matrix agrees - AC6 took one with a field of view of 174 degrees, kept for the frames after)
                            camera_found = agrees && camera_moving_now && CameraSearch::motion_of(CameraSearch::form_of(*best, turned), CameraSearch::matrix_of(*best), CameraSearch::matrix_of(*best_last), camera_motion);
                            if (agrees && !camera_found) {  // (followed: the estimate does not run, see below)
                                camera_points.clear();
                                for (const MotionSample& p : motion_samples) camera_points.push_back({p.x, p.y, p.mx, p.my, p.depth});
                                if (CameraSearch::predict(CameraSearch::form_of(*best, turned), CameraSearch::matrix_of(*best), CameraSearch::matrix_of(*best_last), camera_points, rw, rh))
                                    for (std::size_t i = 0; i < motion_samples.size(); ++i) { motion_samples[i].mx = camera_points[i].mx; motion_samples[i].my = camera_points[i].my; }
                            }
                            // (only frames that move count, here and in the menu: on a still frame any matrix agrees, it says nothing)
                            if (camera_moving_now) {
                                camera_use_state = agrees ? 1 : 2;
                                ++camera_moving;
                                camera_used += agrees ? 1 : 0;
                                camera_none += pairs == 0 ? 1 : 0;
                                camera_capped += pairs >= CameraSearch::kPickPairs ? 1 : 0;
                                if (agrees) ++camera_from[best->key];
                                if (agrees && best_ahead) ++camera_used_ahead;
                                if (best) camera_errors.push_back(best_error / camera_size);
                                if (camera_moving % 60 == 0) {
                                    InterlockedExchange(&sh.camera_share, static_cast<LONG>((camera_used - camera_used_before) * 100 / 60));
                                    camera_used_before = camera_used;
                                }
                                if (camera_moving == 300) {
                                    const float off = camera_errors.empty() ? 0.0f : CameraSearch::median(camera_errors);
                                    std::vector<std::pair<int, std::uint32_t>> from;
                                    for (const auto& [key, n] : camera_from) from.push_back({n, key});
                                    std::sort(from.rbegin(), from.rend());
                                    std::string text;
                                    for (std::size_t i = 0; i < from.size() && i < 8; ++i) { char one[24]; std::snprintf(one, sizeof(one), " %08x:%d", from[i].second, from[i].first); text += one; }
                                    logf("camera search: of 300 frames that moved, the camera found used on %llu (of them values a frame ahead %llu), no pair to try on %llu, pairs cut short on %llu, the best off by %.2f of the motion (median); from%s",
                                         static_cast<unsigned long long>(camera_used), static_cast<unsigned long long>(camera_used_ahead), static_cast<unsigned long long>(camera_none), static_cast<unsigned long long>(camera_capped), off, text.c_str());
                                    camera_moving = camera_used = camera_used_before = camera_none = camera_capped = camera_used_ahead = 0;
                                    camera_errors.clear();
                                    camera_from.clear();
                                }
                            }
                        }
                        if (camera_follows) camera_previous2.swap(camera_previous); else camera_previous2.clear();
                        camera_previous.assign(m.matrix, m.matrix + camera_count);
                        camera_last_frame = m.frame_id;
                        const double t1 = now_seconds();
                        camera_ms_sum += (t1 - t0) * 1000.0;
                        // (a camera found: followed, not estimated - see CameraEstimator::follow)
                        if (camera_found) {
                            CameraEstimator::M3 turn;
                            for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) turn[i][j] = camera_motion.turn[i][j];
                            cam = estimator.follow(turn, CameraEstimator::V3{camera_motion.move[0], camera_motion.move[1], camera_motion.move[2]}, camera_motion.fov, rw, rh, m.camera);
                            ++camera_followed;
                            camera_followed_now = true;
                        } else {
                            cam = estimator.update(motion_samples, rw, rh, m.camera, s.motion_estimated, sh.motion_found != 0);
                        }
                        camera_found = false;
                        estimator_ms_sum += (now_seconds() - t1) * 1000.0; ++estimator_runs;
                        {
                            estimate_rejects.push_back(estimator.last_rejected());
                            if (estimate_rejects.size() > 60) estimate_rejects.pop_front();
                            int rejected = 0;
                            for (const bool r : estimate_rejects) rejected += r;
                            const double share = double(rejected) / double(estimate_rejects.size());
                            const bool reliable = estimate_rejects.size() < 30 || share <= 0.3;
                            estimate_trusted = reliable && !estimator.last_rejected();
                            sh.presenter.estimate_unreliable_pct = reliable ? 0u : static_cast<std::uint32_t>(share * 100.0 + 0.5);
                            if (reliable != estimate_was_trusted) {
                                logf(reliable ? "camera estimate reliable again: the camera model learns from it"
                                              : "camera estimate unreliable (%.0f%% of the last frames unexplained): the camera model does not learn from it meanwhile",
                                     share * 100.0);
                                estimate_was_trusted = reliable;
                            }
                        }
                        flush_ms_sum += renderer.last_flush_ms() + intake_wait_ms;
                        intake_wait_ms = 0;
                        if (estimator_runs >= 300) {
                            const double by_consensus = estimator.consensus_fraction(), counted = estimator.valid_fraction();
                            const double unexplained = estimator.take_rejected_fraction();
                            char own[96] = "";
                            if (s.motion_estimated)
                                std::snprintf(own, sizeof(own), "; own motion vectors: %.0f%% of samples confident, %.0f%% of frames fitted by consensus",
                                              counted * 100.0, by_consensus * 100.0);
                            logf("camera found and followed on %llu of %d frames; the search's part (pairs tried, CameraUse) %.2f ms a frame",
                                 static_cast<unsigned long long>(camera_followed), estimator_runs, camera_ms_sum / estimator_runs);
                            camera_followed = 0;
                            camera_ms_sum = 0;
                            logf("camera estimation: %.2f ms CPU + %.2f ms waiting for the samples per game frame, residual %.2f px, field of view %.1f deg%s, "
                                 "%.0f%% of frames unexplained, depth %s%s",
                                 estimator_ms_sum / estimator_runs, flush_ms_sum / estimator_runs, estimator.last_residual(),
                                 estimator.vertical_fov() * 180.0 / 3.14159265358979, estimator.fov_locked() ? "" : " (learning)",
                                 unexplained * 100.0, m.camera.depth_inverted ? "reversed" : "standard", own);
                            estimator_ms_sum = 0; flush_ms_sum = 0; estimator_runs = 0;
                            // The game's camera was found unusable: the estimate has to do better. When it explains
                            // less than half of the frames for two such stretches in a row, the game's camera stays
                            // (and is not checked again).
                            // (judged on an upscaler's motion vectors only: XPAR's own, estimated from the picture,
                            // are harder to explain and say nothing about the game's camera)
                            if (sh.game_camera_check == 1 && !s.motion_estimated) {
                                poor_estimate_windows = unexplained > 0.6 ? poor_estimate_windows + 1 : 0;
                                if (poor_estimate_windows >= 2) {
                                    InterlockedExchange(&sh.game_camera_check, 2);
                                    logf("the estimated camera explains the motion vectors no better (%.0f%% of frames unexplained): back to the game's own camera",
                                         unexplained * 100.0);
                                }
                            }
                        }
                        if (!estimator_logged) { logf("no camera from the game: estimating it from the upscaler's motion vectors"); estimator_logged = true; }
                        // The upscaler's motion vector settings, once (FSR games).
                        if (!fsr_logged && g_app.shared->fsr.upscale_dispatches) {
                            const FsrStats& fs = g_app.shared->fsr;
                            logf("FSR: render %ux%u -> %ux%u, motion vector scale %g x %g, create flags 0x%x, near %g far %g, field of view %.1f deg",
                                 fs.render_w, fs.render_h, fs.out_w, fs.out_h, fs.mv_scale[0], fs.mv_scale[1], fs.create_flags, fs.near_plane,
                                 fs.far_plane, fs.fov * 180.0 / 3.14159265358979);
                            fsr_logged = true;
                        }
                        if (estimator.game_fov_mode() != logged_fov_mode) {
                            logged_fov_mode = estimator.game_fov_mode();
                            const double deg = 180.0 / 3.14159265358979;
                            if (logged_fov_mode == 1) logf("the game's field of view matches the picture: %.1f deg vertical", m.camera.fov * deg);
                            else if (logged_fov_mode == 2)
                                logf("the game's field of view (%.1f deg) is the horizontal one: %.1f deg vertical", m.camera.fov * deg, 2.0 * std::atan(std::tan(m.camera.fov * 0.5) * rh / rw) * deg);
                            else if (logged_fov_mode == 3)
                                logf("the game's field of view (%.1f deg) does not match the picture: using the learned %.1f deg vertical", m.camera.fov * deg,
                                     estimator.learned_fov() * deg);
                        }
                        if (estimator.fov_locked() && !fov_logged) {
                            logf("field of view learned: %.1f deg vertical", estimator.vertical_fov() * 180.0 / 3.14159265358979);
                            fov_logged = true;
                        }
                    }
                }
                // XPAR's own motion vectors (estimated from the picture) are in uv by construction: nothing to
                // learn, and their noise must not teach a scale.
                if (s.motion_estimated && !(mv_scale.valid && !mv_scale.pixel_units && mv_scale.locked[0] == 1.0 && mv_scale.locked[1] == 1.0)) {
                    mv_scale = MotionVectorScale{};
                    mv_scale.valid = true;
                    mv_scale.locked[0] = mv_scale.locked[1] = 1.0;
                    logf("no motion vectors from the game: estimating them from the picture");
                }
                // (the scale the search settled on, for the warp too: learned from a camera estimated from these same vectors it would only wander)
                const bool from_search = sh.motion_found && !s.motion_estimated;
                if (scale_from_search && !from_search && !s.motion_estimated) mv_scale = MotionVectorScale{};  // (an upscaler's now: learned again)
                scale_from_search = from_search;
                if (from_search) {
                    mv_scale.valid = true;
                    mv_scale.pixel_units = false;
                    mv_scale.locked[0] = sh.motion_scale_x / s.depth_rect.w;
                    mv_scale.locked[1] = sh.motion_scale_y / s.depth_rect.h;
                }
                incoming.s = s;
                incoming.cam = cam;
                incoming.basis = to_basis(cam);
                // Frames that come without a simulation time and with an estimated camera (the ReShade path, its motion estimated or found;
                // an upscaler's data alone): timed at the game's steady pace instead of when they were presented (see FrameClock).
                const double presented = seconds(m.qpc_sim_start ? m.qpc_sim_start : m.qpc_constants);
                source_has_sim = m.qpc_sim_start != 0 && !cam.estimated;  // (a marker of the game's alone does not say it is this frame's: Reflex without a camera, Cyberpunk without DLSS)
                if (!m.qpc_sim_start && (s.motion_estimated || cam.estimated)) source_time = frame_clock.next(m.frame_id, presented);
                else { source_time = presented; frame_clock.reset(); }
                source_frame = m.frame_id;
                g_bench.note_frame(m.frame_id, m.qpc_present);
                frame_times.emplace_back(m.frame_id, source_time);
                if (frame_times.size() > 8) frame_times.pop_front();
                g_app.model.set_camera_trusted((!cam.estimated || estimate_trusted) && !overlay_frame);
                if (!cam.estimated || camera_followed_now || camera_agrees_now) game_camera_t = now_seconds();  // (the game's camera: see measured_orbit)
                camera_agrees_now = false;
                if (!cam.estimated) sh.presenter.estimate_unreliable_pct = 0;
                g_app.model.add_source(m.frame_id, source_time, seconds(qpc_now()), incoming.basis, cam.reset != 0, now_seconds(),
                                       cam.position_epoch);
                if (rec(g_app.csv_sources)) {
                    const auto& c = cam;
                    wr(g_app.csv_sources,
                                 "%llu,%lld,%lld,%lld,%lld,%.4f,%.4f,%.4f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.5f,%.5f,%u,%d,%d,%d",
                                 static_cast<unsigned long long>(m.frame_id), m.qpc_sim_start, m.qpc_constants, m.qpc_present, qpc_now(),
                                 c.pos[0], c.pos[1], c.pos[2], c.fwd[0], c.fwd[1], c.fwd[2], c.up[0], c.up[1], c.up[2],
                                 c.right[0], c.right[1], c.right[2], c.fov, c.aspect, c.reset, int(g_app.model.mouse_gate()),
                                 int(s.has_depth), int(s.has_hudless));
                    // Projection and the game's frame-to-frame reprojection (same line, appended).
                    for (float v : c.view_to_clip) wr(g_app.csv_sources, ",%.7g", v);
                    for (float v : c.clip_to_prev_clip) wr(g_app.csv_sources, ",%.7g", v);
                    wr(g_app.csv_sources, "\n");
                }
                game_has_hud_layers = s.has_hudless && s.has_ui && settings.use_ui_tags;
                // Two independent parts of the no-warp mask: the HUD (only games without HUD layers) and
                // what moves with the camera (every game: third-person character, first-person weapon).
                const bool hud_mask = settings.no_warp_mask && !game_has_hud_layers && s.has_depth;
                // (MotionReference, development - FW_MOTION_REF: what moves with the screen by the game's vectors alone, Renderer::set_motion_reference -
                // held and shown along its own motion between game frames; no follow share, no character hold)
                static const bool motion_ref = GetEnvironmentVariableW(L"FW_MOTION_REF", nullptr, 0) != 0;
                renderer.set_motion_reference(motion_ref);
                const bool attached_mask = (settings.keep_attached || motion_ref) && s.has_depth && s.has_motion;
                const bool mask = hud_mask || attached_mask;
                incoming.masked = mask;
                // Every frame with depth and motion vectors is analysed, whatever is kept still: besides the masks
                // (and the shelved object interpolation) the analysis gives the per-frame fit that locks the motion
                // vector scale and checks the game's camera (camera_check.hpp), which every game needs. (It does
                // nothing without depth or motion vectors.)
                renderer.pass_stamp(Renderer::kPassStart);
                // Floor release (debug test): only while turns are predicted around a measured orbit pivot - its depth
                // value through the frame's projection (row vector: clip = (0, 0, z, 1) * view_to_clip).
                float floor_pivot_depth = 0.0f;
                if (settings.floor_release && measured_orbit() && g_app.model.orbit() > 0) {
                    const float* p = cam.view_to_clip;
                    const double z = g_app.model.orbit() * view_z_sign(p);
                    const double cz = z * p[10] + p[14], cw = z * p[11] + p[15];
                    if (std::fabs(cw) > 1e-9 && cz / cw > 0) floor_pivot_depth = float(cz / cw);
                }
                renderer.set_rig_check(true);  // (objects the player follows by turning are not held: see cs_analyze)
                // (after the camera search judged this frame against the motion sampled at ingest: never against motion made from the camera judged)
                if (camera_followed_now && mv_scale.valid)
                    renderer.fill_from_camera(cam.clip_to_prev_clip, float(mv_scale.scale(0, s.depth_rect.w)), float(mv_scale.scale(1, s.depth_rect.h)));
                camera_followed_now = false;
                renderer.analyze_motion(s, cam.clip_to_prev_clip, float(mv_scale.scale(0, s.depth_rect.w)),
                                        float(mv_scale.scale(1, s.depth_rect.h)), mv_scale.valid, cam.depth_inverted != 0,
                                        settings.near_camera_rule != 0, settings.turn_rule != 0, m.frame_id, floor_pivot_depth);
                // (StencilMask=1, development: the character from the game's stencil - see Renderer::stencil_character)
                static const bool stencil_mask = GetEnvironmentVariableW(L"FW_STENCIL_MASK", nullptr, 0) != 0;
                if (stencil_mask)
                    renderer.stencil_character(s, cam.view_to_clip, cam.clip_to_prev_clip, float(mv_scale.scale(0, s.depth_rect.w)), float(mv_scale.scale(1, s.depth_rect.h)),
                                               mv_scale.valid, cam.depth_inverted != 0);
                sh.presenter.character_source = stencil_mask ? renderer.character_source() : 0u;
                if (stencil_mask) {  // (development: how often the stencil came, and the character was found - and each switch, why)
                    static std::uint64_t last_frame = 0;
                    static int frames = 0, without = 0, found = 0, gaps = 0;
                    static bool was_found = false;
                    ++frames;
                    if (!s.has_stencil) ++without;
                    if (last_frame && m.frame_id != last_frame + 1) ++gaps;
                    last_frame = m.frame_id;
                    const bool now = renderer.character_source() == 1;
                    if (now) ++found;
                    if (now != was_found)
                        logf("stencil: %s at frame %llu (stencil %s, %s)", now ? "found" : "lost", static_cast<unsigned long long>(m.frame_id),
                             s.has_stencil ? "in" : "missing", renderer.stencil_report().c_str());
                    was_found = now;
                    if (frames == 300) {
                        logf("stencil: of 300 frames taken in, %d without the stencil, %d found, %d after a game frame skipped", without, found, gaps);
                        frames = without = found = gaps = 0;
                    }
                }
                {   // (the panel's Relearn - or the test bench's: the presenter's scores start over too - kept, the add-on was handed
                    // the same point again a second later, EDF6 2026-11-24. The add-on's own drops keep them: see hud_learn.cpp)
                    static std::uint32_t relearn_seen = settings.hud_relearn + sh.presenter.bench_relearn;
                    if (settings.hud_relearn + sh.presenter.bench_relearn != relearn_seen) {
                        relearn_seen = settings.hud_relearn + sh.presenter.bench_relearn;
                        renderer.hud_learn_forget();
                        logf("HUD: Relearn - everything learned of the game's HUD forgotten (candidates, layer check, colour fit, detected map)");
                    }
                }
                renderer.set_probe_csv(rec(g_app.csv_probe));  // (diagnostics: every probed frame - see hud_learn_rules.hpp)
                renderer.score_hud_probe(s, cam.clip_to_prev_clip, cam.reset != 0);  // (HUD learning: see hud_learn.hpp)
                sh.presenter.hud_learn_pick = renderer.hud_learn_pick();
                sh.presenter.hud_learn_fail = renderer.hud_learn_fail();
                // Whole characters held (option): before the mask and the moving objects, which both read the analysis.
                int rec_share_mode = -1;  // (for the sequence recording: the share step's mode this frame, -1 not run)
                bool rec_orbit = false;
                {
                    static bool was_holding = false, was_sharing = false;
                    rec_share_mode = -1; rec_orbit = false;
                    // (or by the share of the turn each spot follows, Settings::follow_share: against the camera's whole motion
                    // when the warp turns around an orbit, as it does then)
                    const bool sharing = settings.follow_share != 0 && attached_mask && !motion_ref;
                    if (sharing) {
                        if (!was_sharing) renderer.reset_share();
                        const bool orbit_warp = measured_orbit() && g_app.model.orbit() > 0;
                        // (two shares, Settings::share_from_input: this frame's turn the input's if there was any input since a
                        // little before the frame the motion is measured from - the game's previous frame for its own motion
                        // vectors, the previous one taken for XPAR's estimate - otherwise the rest's: a car's steering, a camera
                        // turning by itself)
                        int share_mode = 0;
                        if (settings.share_from_input && frame_times.size() >= 2) {
                            const auto& prev = frame_times[frame_times.size() - 2];
                            double prev_t = prev.second;
                            if (!s.motion_estimated && prev.first + 1 != m.frame_id && g_app.model.frame_interval() > 0)
                                prev_t = source_time - g_app.model.frame_interval();
                            share_mode = g_app.model.input_active(prev_t - PoseModel::kInputLately, source_time) ? 1 : 2;
                        }
                        rec_share_mode = share_mode; rec_orbit = orbit_warp;
                        renderer.set_share_diag(rec(g_app.csv_share) != nullptr, m.frame_id);
                        // (the share measured against the camera's whole motion - its matrix explains the scenery, turn and movement
                        // alike; see Renderer::set_share_whole. An estimated camera too: measured against the turn alone, the scenery
                        // of a camera moving as it turns came out 0.7 and followed that much of the turn, a fast turn's scenery 41 px
                        // off in RE2. Recordings: Enshrouded's error -68%, RE2 -25%, AC6 -17%; synthetic orbit_est -58..63%)
                        renderer.set_share_whole(true);
                        // (the projection against the frame before - a zoom, aiming's field of view: see Renderer::set_projection_changed)
                        static float prev_sx = 0.0f, prev_sy = 0.0f;
                        const float sx = cam.view_to_clip[0], sy = cam.view_to_clip[5];
                        renderer.set_projection_changed(prev_sx != 0.0f && (std::fabs(sx - prev_sx) > 1e-5f * std::fabs(prev_sx) ||
                                                                             std::fabs(sy - prev_sy) > 1e-5f * std::fabs(prev_sy)));
                        prev_sx = sx; prev_sy = sy;
                        renderer.follow_share(s, cam.clip_to_prev_clip, mv_scale.valid, cam.depth_inverted != 0, orbit_warp, share_mode);
                    }
                    // (diagnostics read back from earlier game frames)
                    for (const auto& d : renderer.take_share_diags()) {
                        if (!rec(g_app.csv_share)) continue;
                        wr(g_app.csv_share, "%llu,%d", static_cast<unsigned long long>(d.frame), d.mode);
                        for (int k = 0; k < 12; ++k) wr(g_app.csv_share, ",%d", d.v[k]);
                        for (int b = 0; b < 12; ++b) wr(g_app.csv_share, ",%.4f", d.band_a[b]);
                        for (int b = 0; b < 12; ++b) wr(g_app.csv_share, ",%.4f", d.band_b[b]);
                        wr(g_app.csv_share, "\n");
                    }
                    was_sharing = sharing;
                    const bool holding = !sharing && !motion_ref && settings.hold_characters != 0 && attached_mask && mv_scale.valid;
                    if (holding) {
                        if (!was_holding) renderer.reset_still();
                        renderer.hold_characters(s, cam.clip_to_prev_clip, cam.view_to_clip, mv_scale.valid, cam.depth_inverted != 0);
                    }
                    was_holding = holding;
                }
                // Frame generation (the game's own): its generated images made ready for the warp here.
                renderer.pass_stamp(Renderer::kPassAnalyze);
                if (own_engine_on() && s.generated > 0) {
                    // (sequence recording: the generated images as the game made them - gen_<index>_<i>.bin, see SequenceRecorder)
                    if (g_rec.active)
                        for (int i = 0; i < s.generated; ++i) renderer.record_generated(m.frame_id, i);
                    renderer.prepare_generated(s, float(mv_scale.scale(0, s.depth_rect.w)), float(mv_scale.scale(1, s.depth_rect.h)), mv_scale.valid,
                                               settings.use_ui_tags != 0, cam.depth_inverted != 0);
                    last_generated = now_seconds();
                    if (!generation_logged) {
                        logf("frame generation: showing the game's generated images (%d per frame), each moved to the displayed camera", s.per_frame);
                        generation_logged = true;
                    }
                }
                renderer.pass_stamp(Renderer::kPassObjects);
                renderer.intake_break(2);  // (HUD, mask and memory a piece of their own - see set_intake_gate)
                if (mask) {
                    // HUD from the upscaler's output only when chosen (opt-in: its colour model cannot be
                    // proven for every game); otherwise the learned HUD map, which works everywhere.
                    IngestedSource for_mask = s;
                    if (!settings.hud_from_scene) for_mask.has_scene = false;
                    // (the check of the game's HUD layer starts over when the option is off: no layer is taken then)
                    if (!settings.game_hud_layers) renderer.reset_layer_trust();
                    renderer.build_no_warp_mask(for_mask, cam.clip_to_prev_clip, hud_mask, s.has_motion && mv_scale.valid, attached_mask,
                                                cam.depth_inverted != 0, settings.hud_from_scene == 2,
                                                settings.hud_fill != 0 && (settings.warp_engine == 1 || !latewarp.ready()),
                                                settings.warp_engine == 1 || !latewarp.ready() ? static_cast<int>(settings.stretch_width) : 0,
                                                settings.hold_reticles != 0, settings.follow_share != 0 && !motion_ref);
                    // Background memory (option, XPAR engine): the scenery last seen behind held pixels and just
                    // beyond the frame, for what the warp uncovers there.
                    if (settings.background_memory && (settings.warp_engine == 1 || !latewarp.ready())) {
                        renderer.update_memory(s, cam.clip_to_prev_clip, cam.depth_inverted != 0, m.frame_id == memory_frame + 1);
                        memory_frame = m.frame_id;
                        renderer.pass_stamp(Renderer::kPassMemory);
                    }
                    if (++mask_builds >= 300 && diag()) {
                        mask_builds = 0;
                        const HudStats hs = renderer.take_hud_stats();
                        if (hs.scene_frames) {
                            double fits = 0;
                            for (int i = 0; i + 1 < 18; ++i) fits += hs.scene_pass_ms[i];
                            logf("HUD from the upscaler's output: %d frames, %.1f%% of the screen on average; GPU ms per frame: fits %.2f, final %.2f",
                                 hs.scene_frames, 100.0 * hs.scene_share_sum / hs.scene_frames, fits / hs.scene_frames,
                                 hs.scene_pass_ms[17] / hs.scene_frames);
                        }
                        if (hs.frames)
                            logf("HUD detection: %d frames, learned from %d (HUD-like share %.0f%%), %d with too little detail, %d held back by the guard"
                                 " (telling px a frame: unchanged %.0f, changed %.0f)%s",
                                 hs.frames, hs.learned, hs.learned ? 100.0 * hs.share_sum / hs.learned : 0.0, hs.too_little, hs.guarded,
                                 hs.evidence_sum / hs.frames, hs.changed_sum / hs.frames,
                                 settings.hud_from_scene == 2 && hs.scene_frames ? (renderer.learning_stalled()
                                     ? " - barely learning: the upscaler output's HUD taken without its confirmation"
                                     : " - confirming the upscaler output's HUD") : "");
                    }
                    if (!mask_logged) { logf("no-warp mask: %s%s", hud_mask ? "HUD (the game has no HUD layers)" : "", attached_mask ? (hud_mask ? " + character/weapon" : "character/weapon") : ""); mask_logged = true; }
                    if (settings.hold_reticles && attached_mask && !reticles_logged) {
                        logf("sight reticles: what is on the glass the character/weapon encloses is learned as a layer that moves with the gun (option, XPAR engine)");
                        reticles_logged = true;
                    }
                    if (hud_mask && s.has_hudless && !s.has_ui && !hudless_hud_logged) {
                        logf("HUD: found from the game's HUD-less picture (sent without a UI layer)");
                        hudless_hud_logged = true;
                    }
                    // The game's HUD layer checked (see Renderer::layer_trust): the verdict to the add-on and the log (and the
                    // check's numbers every 300 frames while it runs).
                    const int trust = renderer.layer_trust();
                    static std::uint64_t check_logged = 0;
                    if (trust == 0 && renderer.layer_frames_checked() >= check_logged + 300) {
                        check_logged = renderer.layer_frames_checked();
                        logf("HUD layer check: %llu frames, the layer covers %.1f%% of the screen on them, %.0f%% of that drawn over the "
                             "finished picture", static_cast<unsigned long long>(check_logged), 100.0 * renderer.layer_cover_share(),
                             100.0 * renderer.layer_drawn_over_share());
                    }
                    if (trust == 0 && renderer.layer_frames_checked() < check_logged) check_logged = 0;
                    if (trust != int(sh.presenter.layer_trust)) {
                        if (trust == 1)
                            logf("HUD: the game's own HUD layer checked - %.0f%% of what it covers is drawn over the finished picture: it is the "
                                 "HUD (frames without it show none)", 100.0 * renderer.layer_drawn_over_share());
                        else if (trust == 2)
                            logf("HUD: the layer taken as the game's HUD is not drawn over the finished picture (%.0f%% of it, covering %.1f%% "
                                 "of the screen): not a HUD - ignored, the HUD is detected", 100.0 * renderer.layer_drawn_over_share(),
                                 100.0 * renderer.layer_cover_share());
                        sh.presenter.layer_trust = std::uint32_t(trust);
                    }
                    // (for the panel: where the HUD comes from - a checked layer the game hides counts as its HUD layer)
                    const bool own_layer = (s.has_ui && !s.has_hudless && trust != 2) || (!s.has_ui && !s.has_hudless && renderer.layer_hides_hud() && (trust == 1 || !s.has_scene));
                    sh.presenter.hud_source = !hud_mask ? (game_has_hud_layers ? 1u : 0u) : s.has_hudless && !s.has_ui ? 2u
                                              : own_layer ? (s.hud_learned ? 7u : 3u)
                                              : settings.hud_from_scene && s.has_scene ? (settings.hud_from_scene == 2 ? 5u : 4u) : 6u;
                    // (every 600 frames: how many had the game's own HUD layer, how many fell back to detecting it)
                    ++hud_source_counts[std::min<std::uint32_t>(sh.presenter.hud_source, 7)];
                    if (++hud_source_frames >= 600) {
                        logf("HUD source over %u frames: game's HUD layers %u, HUD-less picture %u, game's own HUD layer %u, learned HUD point %u, detected %u (frames with a UI layer %u, with a HUD-less picture %u); a colour layer's blend measured: %s, its colour %s, %s",
                             hud_source_frames, hud_source_counts[1], hud_source_counts[2], hud_source_counts[3], hud_source_counts[7],
                             hud_source_counts[4] + hud_source_counts[5] + hud_source_counts[6], hud_with_ui, hud_with_hudless,
                             renderer.blend_linear() ? "linear light" : "stored values", renderer.layer_linear() ? "linear" : "as stored",
                             renderer.layer_fits() ? "laid as it holds it - its colour used" : "not laid as it holds it - its coverage alone");
                        hud_source_frames = hud_with_ui = hud_with_hudless = 0;
                        for (auto& n : hud_source_counts) n = 0;
                    }
                    hud_with_ui += s.has_ui ? 1u : 0u;
                    hud_with_hudless += s.has_hudless ? 1u : 0u;
                    if (hud_mask && s.has_ui && !s.has_hudless && !layer_hud_logged) {
                        logf("HUD: taken from the game's own HUD layer (the add-on found it where the game blends it onto the picture)");
                        layer_hud_logged = true;
                    }
                }
                // Sequence recording: this frame, as taken in, and its line in frames.txt.
                if (g_rec.active && !g_rec.crop && renderer.record_frame(m.frame_id, s.has_ui)) {
                    char line[1600];
                    int len = std::snprintf(line, sizeof(line),
                        "frame %llu time %.6f color_rect %u %u %u %u depth_rect %u %u %u %u mv_scale %.9g %.9g %d depth_inverted %u estimated %u "
                        "ui %d hudless %d share_mode %d orbit %d motion_estimated %d view_to_clip", static_cast<unsigned long long>(m.frame_id), source_time,
                        s.color_rect.x, s.color_rect.y, s.color_rect.w, s.color_rect.h, s.depth_rect.x, s.depth_rect.y, s.depth_rect.w,
                        s.depth_rect.h, mv_scale.scale(0, s.depth_rect.w), mv_scale.scale(1, s.depth_rect.h), int(mv_scale.valid),
                        cam.depth_inverted, cam.estimated, int(s.has_ui), int(s.has_hudless), rec_share_mode, int(rec_orbit), int(s.motion_estimated));
                    for (float v : cam.view_to_clip) len += std::snprintf(line + len, sizeof(line) - len, " %.9g", v);
                    len += std::snprintf(line + len, sizeof(line) - len, " clip_to_prev_clip");
                    for (float v : cam.clip_to_prev_clip) len += std::snprintf(line + len, sizeof(line) - len, " %.9g", v);
                    // (frame generation shown with the frame: its images' numbers - gen_<index>_<i>.bin beside the frame)
                    if (own_engine_on() && s.generated > 0) {
                        len += std::snprintf(line + len, sizeof(line) - len, " per_frame %d gen_index", s.per_frame);
                        for (int i = 0; i < s.generated; ++i) len += std::snprintf(line + len, sizeof(line) - len, " %d", s.gen_index[i]);
                    }
                    g_rec.note(m.frame_id, line);
                } else if (g_rec.active) {
                    ++g_rec.dropped;
                }
                ++stat_sources;
                if (s.per_frame > 0) { fg_per_frame = s.per_frame; fg_per_frame_t = now_seconds(); }
                if (!renderer.split()) commit_incoming();
            }
            return s.valid;
        };
        // Both steps on the current command list (the refresh itself, without pacing): the samples, if
        // any, are waited for in between.
        auto take_in = [&](int newest) {
            if (!take_in_start(newest)) return false;
            if (intake.sampled) {
                const double w0 = now_seconds();
                renderer.flush_and_wait();
                intake_wait_ms += (now_seconds() - w0) * 1000.0;
            }
            take_in_finish();
            return true;
        };
        // What the intake's motion fits teach (they come back a few frames later): the motion vectors' scale and whether the
        // game's camera matches them - wherever the intake runs (here, or the intake in the game below).
        auto learn_from_fit = [&](const MotionFit& fit) {
            if (!source.motion_estimated && !scale_from_search && mv_scale.add(fit, source.depth_rect.w, source.depth_rect.h))
                logf("motion vectors locked: %s, scale %.4g x %.4g (sign %+.0f %+.0f), fit quality %.3f",
                     mv_scale.pixel_units ? "render pixels" : std::fabs(std::fabs(mv_scale.locked[0]) - 1) < 1e-9 ? "uv" :
                     std::fabs(std::fabs(mv_scale.locked[0]) - 0.5) < 1e-9 ? "ndc" : "custom units", mv_scale.scale(0, source.depth_rect.w),
                     mv_scale.scale(1, source.depth_rect.h), mv_scale.locked[0] < 0 ? -1.0 : 1.0, mv_scale.locked[1] < 0 ? -1.0 : 1.0,
                     mv_scale.quality);
            // The game's own camera against its motion vectors (camera_check.hpp): when they never agree
            // while the camera moves, the camera is estimated from the motion vectors from here on.
            if (have_source_kind && !source_was_estimated && g_app.shared->game_camera_check == 0 &&
                camera_check.verdict == CameraCheck::kUndecided) {
                const auto verdict = camera_check.add(fit.gc, fit.gg, fit.cc, fit.samples, mv_scale.valid);
                if (verdict == CameraCheck::kTrusted)
                    logf("the game's camera matches its motion vectors");
                else if (verdict == CameraCheck::kUnusable) {
                    InterlockedExchange(&g_app.shared->game_camera_check, 1);
                    poor_estimate_windows = 0;
                    logf("the game's camera does not match its motion vectors (%d of %d frames with camera motion): "
                         "estimating the camera from the motion vectors instead", camera_check.consistent, camera_check.frames);
                }
            }
        };
        // The intake in the game (dev/PLAN_intake_in_game.md 2c, App::game_intake): each new frame taken in on the game's own queue
        // into a set the exe has let go of, the finished set handed over (Shared::handoff) - nothing else here: no refresh, no warp.
        if (g_app.game_intake) {
            static ID3D12CommandQueue* on_queue = nullptr;
            static int write_set = 0;           // (the handoff set the renderer's set being written stands for: two, in turn)
            static std::uint64_t handed = 0;    // (sets handed over)
            static std::uint64_t waiting_seen = 0;
            static double sent_after_present_ms = 0;
            static std::uint32_t sent_count = 0;
            Handoff& ho = sh.handoff;
            presented_last = paced_last = false;  // (no swap chain to wait for at the top of the loop: nothing is presented here)
            // (development - dev/handoff_e2e: the game side held, as if its thread had stopped - no heartbeat, nothing taken in)
            if (g_app.game_pause.load()) { sleep_until(qpc_now() + g_qpc_frequency / 1000); continue; }
            InterlockedExchange64(&ho.game_beat_qpc, qpc_now());
            auto stop = [&](LONG reason) { if (ho.game_side) logf("the intake in the game stops (reason %ld)", reason); ho.reason = reason; ho.game_side = 0; };
            if (!renderer.session_open(sh.session)) {
                held.clear(); source = {}; source_frame = 0; intake.slot = -1; incoming = {};
                renderer.set_share_sets(true);
                renderer.set_share_names(GetCurrentProcessId(), sh.session);
                renderer.drop_sets();  // (sets of a session before carry its name: made again under this one's)
                if (!renderer.open_session(sh.producer_pid, sh.session, error)) { stop(1); Sleep(100); continue; }
                logf("session %llu opened (the intake in the game)", static_cast<unsigned long long>(sh.session));
                ho.sets = 2;
                for (auto& hs : ho.set) { hs.state = kSetFree; hs.warp_release = 0; }
                write_set = 0;
            }
            ID3D12CommandQueue* q = g_app.game_queue.load();
            if (q != on_queue && renderer.set_intake_queue(q)) {
                on_queue = q;
                logf("intake on the game's own queue");
            }
            if (on_queue && !renderer.split()) renderer.set_split(true);
            if (!on_queue || !renderer.split()) { stop(2); sleep_until(qpc_now() + g_qpc_frequency / 1000); continue; }
            // (slots back to the game once their intake has run - as below)
            for (auto it = held.begin(); it != held.end();) {
                if (it->slot != intake.slot && renderer.intake_completed(it->release_value)) {
                    InterlockedCompareExchange(&sh.slots[it->slot].state, kFree, kReading);
                    it = held.erase(it);
                } else ++it;
            }
            // A finished intake: handed over.
            if (renderer.intake_pending() && renderer.show_intake()) {
                commit_incoming();
                Renderer::SetExport ex;
                HandoffSet& hs = ho.set[write_set];
                if (renderer.export_shown(ex)) {
                    hs.count = std::uint32_t(ex.count);
                    for (int k = 0; k < ex.count; ++k)
                        hs.tex[k] = {ex.tex[k].id, std::uint32_t(ex.tex[k].gen), ex.tex[k].w, ex.tex[k].h, ex.tex[k].format};
                    std::memcpy(hs.meta, ex.meta, sizeof(hs.meta));
                    std::memcpy(hs.info, ex.info, sizeof(hs.info));
                    static_assert(sizeof(IngestedSource) <= sizeof(HandoffSet::source), "the frame fits the handoff set");
                    std::memcpy(hs.source, &source, sizeof(IngestedSource));
                    hs.camera = source_camera;
                    hs.frame_id = source_frame;
                    hs.serial = ++handed;
                    hs.source_time = source_time;
                    hs.taken_qpc = qpc_now();
                    hs.flags = (source_has_sim ? 1u : 0u) | (source_camera.reset ? 4u : 0u) | (source.motion_estimated ? 8u : 0u) |
                               (game_has_hud_layers ? 16u : 0u) | (mv_scale.valid ? 32u : 0u) | 2u;
                    hs.position_epoch = source_camera.position_epoch;
                    hs.mv_scale[0] = float(mv_scale.scale(0, source.depth_rect.w));
                    hs.mv_scale[1] = float(mv_scale.scale(1, source.depth_rect.h));
                    InterlockedExchange(&hs.state, kSetReady);
                } else {
                    InterlockedExchange(&hs.state, kSetFree);
                }
                write_set = (write_set + 1) % 2;
            }
            // The next frame, into the set the exe has let go of (its warps past it) - never a wait: no free set, no intake.
            HandoffSet& next = ho.set[write_set];
            const bool free_set = next.state == kSetFree && ho.warp_fence_value >= next.warp_release;
            const int newest = !renderer.intake_pending() && intake.slot < 0 ? find_newest() : -1;
            if (newest >= 0 && sh.slots[newest].camera.estimated) {
                stop(3);  // (an estimated camera needs the CPU between the intake's steps - today's path, see step 4)
            } else if (newest >= 0 && free_set) {
                InterlockedExchange(&next.state, kSetWriting);
                // (what the intake makes for the warp follows the exe's display - its values, see Handoff)
                renderer.set_warp_ahead(ho.warp_ahead);
                renderer.set_held_between(ho.held_between != 0, ho.held_back);
                renderer.set_objects_between(int(ho.objects_between), ho.objects_back);
                renderer.begin_intake();
                renderer.set_intake_piece(0);
                const bool taken = take_in_start(newest);
                const bool valid = taken && !intake.sampled && take_in_finish();
                renderer.submit_work();
                if (!renderer.intake_at_present()) {  // (where in the game's frame it went in: after its last present by this much)
                    const std::int64_t p = g_app.last_present_qpc.load();
                    if (p) { sent_after_present_ms += double(qpc_now() - p) * 1000.0 / double(g_qpc_frequency); ++sent_count; }
                }
                if (valid) renderer.mark_intake_complete();
                else InterlockedExchange(&next.state, kSetFree);
                ho.game_side = 1;
            } else if (newest >= 0 && sh.slots[newest].frame_id != waiting_seen) {
                waiting_seen = sh.slots[newest].frame_id;
                if (!free_set) InterlockedIncrement64(&ho.frames_skipped);
            }
            renderer.set_log_stamps(diag());  // (the passes' GPU times read back for the log alone - as for the exe)
            {  // (the intake's readbacks: its notes, its motion fits - as below for the exe)
                for (const auto& note : renderer.take_notes()) logf("%s", note.c_str());
                MotionFit fit;
                if (renderer.take_motion_fit(fit)) learn_from_fit(fit);
            }
            // What the intake in the game costs, every 10 s (dev/PLAN_intake_in_game.md 2d): its GPU time on the game's queue per
            // frame taken in - as the exe's "presenter GPU" line breaks it down - its submissions there, this thread's CPU time
            // (it polls inside the game's process), and the sets handed over / frames left out for want of a free set.
            {
                static double last = 0;
                static std::uint64_t cpu_before = 0, handed_before = 0;
                static LONG64 skipped_before = 0;
                const double t = now_seconds();
                auto thread_cpu = []() {
                    FILETIME c{}, e{}, k{}, u{};
                    if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) return std::uint64_t(0);
                    return (std::uint64_t(k.dwHighDateTime) << 32 | k.dwLowDateTime) + (std::uint64_t(u.dwHighDateTime) << 32 | u.dwLowDateTime);
                };
                if (last == 0) { last = t; cpu_before = thread_cpu(); handed_before = handed; skipped_before = ho.frames_skipped; renderer.take_gpu_usage(); renderer.take_submissions(); renderer.take_pass_times(); }
                else if (t - last >= 10.0) {
                    const double span = t - last;
                    const std::uint64_t cpu = thread_cpu();
                    const auto u = renderer.take_gpu_usage();
                    const auto subs = renderer.take_submissions();
                    const double n = std::max<double>(1, u.split);
                    logf("the intake in the game: %.1f frames/s taken in on the game's queue, %.2f ms GPU each (reaching the game's textures %.2f, "
                         "depth+motion %.2f, colour copies %.2f, HUD/masks/motion %.2f) | %.1f submissions/s there | this thread's CPU %.1f%% of a core | "
                         "sets handed over %.1f/s, frames left out (no set free) %.1f/s",
                         u.intakes / span, u.intakes ? u.intake_ms / u.intakes : 0.0, u.access_ms / n, u.depth_ms / n, u.colour_ms / n, u.rest_ms / n,
                         (subs[0] + subs[1]) / span, double(cpu - cpu_before) * 1e-7 / span * 100.0, double(handed - handed_before) / span,
                         double(ho.frames_skipped - skipped_before) / span);
                    const Renderer::PassTimes pt = renderer.take_pass_times();
                    if (pt.frames) {
                        const double k = 1.0 / pt.frames;
                        logf("game frame GPU by pass (ms, %u frames): motion analysis %.2f, moving objects / generated images %.2f, HUD %.2f, "
                             "character/weapon + stretch %.2f, mask %.2f, background memory %.2f", pt.frames, pt.ms[Renderer::kPassAnalyze] * k,
                             pt.ms[Renderer::kPassObjects] * k, pt.ms[Renderer::kPassHud] * k, pt.ms[Renderer::kPassCharacter] * k,
                             pt.ms[Renderer::kPassMask] * k, pt.ms[Renderer::kPassMemory] * k);
                    }
                    const auto kept = renderer.take_deferred_stats();
                    if (renderer.intake_at_present())
                        logf("the intake in the game: sent at the game's present (IntakeAtPresent) - %u, kept %.2f ms on average from recorded to sent",
                             kept.first, kept.second);
                    else if (sent_count)
                        logf("the intake in the game: sent %.2f ms after the game's last present on average (%u)", sent_after_present_ms / sent_count, sent_count);
                    sent_after_present_ms = 0; sent_count = 0;
                    static int memory_reports = 0;  // (what its video memory holds, once a minute - as the exe's)
                    if (memory_reports++ % 6 == 0) logf("the intake in the game, memory: %s", renderer.memory_report().c_str());
                    last = t; cpu_before = cpu; handed_before = handed; skipped_before = ho.frames_skipped;
                }
            }
            // (new frames looked for every half millisecond - waited for without spinning: a precise wait spins its last half millisecond,
            // which here was all of it - ~40% of a core at time-critical priority inside the game's process, dev/handoff_e2e)
            sleep_until(qpc_now() + g_qpc_frequency / 2000, false);
            continue;
        }
        // (this exe while the game side takes the frames in - see App::game_intake: it warps only, from the sets handed over)
        const bool from_game = !g_app.in_process && sh.handoff.game_side == 1 &&
                               qpc_now() - sh.handoff.game_beat_qpc < g_qpc_frequency / 2;  // (a game side that stopped: frames taken in here again)
        if (from_game != renderer.warp_only()) {
            if (renderer.wait_idle()) {
                renderer.set_warp_only(from_game);
                intake.slot = -1; incoming = {};  // (an intake of this exe's own under way: dropped - the GPU is past it, its slot goes back)
                // (release values left by an exe before this one count on its fence, not this one's: none kept)
                if (from_game) for (auto& o : sh.handoff.set) if (o.state != kSetWriting) o.warp_release = 0;
                logf("%s", from_game ? "the intake in the game: this presenter warps only, from the sets the game side hands over"
                                     : "the intake in the game stopped: frames taken in here again");
            }
        }
        if (from_game && !renderer.split()) renderer.set_split(true);
        // DWM composes shortly after each vblank; a frame that is not finished by then waits a
        // whole refresh. Render `lead` ms before the next vblank so the GPU has room even when the
        // game delays our work.
        vblank.set_display_hz(g_app.display_mode_hz.load());
        vblank.update(renderer.present_stats());
        // DWM composes ~3 ms after each vblank and shows the result at the following vblank; with a
        // frame latency of 1 the swapchain only frees us at that display vblank, leaving ~2.5 ms. With a
        // lead we allow one queued frame and wake `lead` ms before each composition instead, one frame
        // per refresh (a new target is always a later vblank than the previous one).
        if (settings.present_lead_auto && vblank.valid()) {
            const double d = auto_lead.target_ms - auto_lead.lead_ms;
            auto_lead.lead_ms += std::clamp(d, -0.01, 0.03);  // per refresh: at most 1.2 ms/s down, 3.6 ms/s up
        }
        const double lead_ms = settings.present_lead_auto ? auto_lead.lead_ms : double(settings.present_lead_ms);
        const bool paced = lead_ms > 0 && vblank.valid();
        frame_tick = frame_vblank = 0;
        paced_last = paced;
        // Split queues with XPAR's own engine when paced (Latewarp and the unpaced path record everything on
        // the realtime queue). Switched only while no frame is being taken in.
        {
            // (and always while it warps only: the sets handed over are split queues' sets - see Renderer::import_shown)
            const bool want_split = renderer.warp_only() || (paced && (settings.warp_engine == 1 || !latewarp.ready()));
            if (want_split != renderer.split() && intake.slot < 0) {
                if (renderer.intake_pending() && renderer.show_intake()) commit_incoming();
                if (!renderer.intake_pending() && renderer.set_split(want_split)) {
                    // (the GPU is idle now: every slot still held can go back to the game)
                    for (const auto& entry : held) InterlockedCompareExchange(&sh.slots[entry.slot].state, kFree, kReading);
                    held.clear();
                    logf("split queues %s", renderer.split() ? "on: game frames are taken in on their own GPU queue" : "off");
                }
            }
        }
        renderer.set_frame_latency(paced ? 2 : 1);
        if (paced) {
            const double f = double(g_qpc_frequency);
            const std::int64_t lead = static_cast<std::int64_t>(lead_ms * 1e-3 * f);
            const std::int64_t compose = static_cast<std::int64_t>(2.5e-3 * f);  // composition deadline after a vblank
            const std::int64_t now_q = qpc_now();
            // (Pacing to the screen's own refreshes, VRR or not: XPAR's window is always composed by Windows, so a VRR
            // screen runs at its maximum with it - a pace below that, Blur Busters' VRR rule, only repeated frames;
            // tried 2026-10-07, the TV stayed at 119 Hz with NVIDIA's windowed G-SYNC on, for the presenter as well.)
            std::int64_t v = vblank.next_after(now_q - compose + lead);  // first vblank whose deadline - lead is ahead
            if (last_target_vblank && v <= last_target_vblank + static_cast<std::int64_t>(vblank.period / 2))
                v = last_target_vblank + static_cast<std::int64_t>(vblank.period);
            last_target_vblank = v;
            // New game frames are taken in while waiting for the refresh, each as its own GPU submission, so
            // the refresh itself only warps (taking a frame in costs several ms of GPU at 4K). One that
            // arrives too close to the refresh waits until just after it.
            const std::int64_t tick = v + compose - lead;
            frame_tick = tick; frame_vblank = v;
            renderer.set_intake_window(tick, static_cast<std::int64_t>(vblank.period));  // (the intake between the warps - see set_intake_gate)
            const std::int64_t budget = static_cast<std::int64_t>((intake_ms + 1.0) * 1e-3 * f);
            const bool can_take_in = g_app.visible && !generation_aside() && renderer.session_open(sh.session) && !renderer.warp_only() &&
                                     sh.backbuffer_width == renderer.width() && sh.backbuffer_height == renderer.height();
            for (;;) {
                const std::int64_t t = qpc_now();
                // A frame taken in on the intake queue whose GPU work has finished: shown from now on.
                if (renderer.intake_pending() && renderer.show_intake()) commit_incoming();
                // A frame whose motion samples are on their way: finished as soon as the GPU has them, and
                // before the refresh at the latest (with split queues after it, if not back by then: its
                // work cannot delay the warp there).
                if (intake.slot >= 0) {
                    if (renderer.intake_completed(intake_fence) || (t >= tick && !renderer.split())) {
                        const double w0 = now_seconds();
                        renderer.wait_for_intake(intake_fence);
                        const double w1 = now_seconds();
                        intake_wait_ms += (w1 - w0) * 1000.0;
                        renderer.begin_intake();
                        renderer.set_intake_piece(1);
                        const bool valid = take_in_finish();
                        renderer.submit_work(true);
                        if (valid) renderer.mark_intake_complete();
                        const double sample_ms = intake_cpu_ms + (w1 - w0) * 1000.0 + (now_seconds() - w1) * 1000.0;
                        intake_ms = std::clamp(0.8 * intake_ms + 0.2 * std::max<double>(renderer.last_intake_gpu_ms(), sample_ms), 2.0, 12.0);
                        if (++intakes % 600 == 0) logf("game frames taken in between refreshes: %.1f ms each (smoothed)", intake_ms);
                        continue;
                    }
                    if (t >= tick) break;
                    sleep_until(std::min(tick, t + static_cast<std::int64_t>(2.5e-4 * double(g_qpc_frequency))));
                    continue;
                }
                if (t >= tick) break;
                // With split queues a new frame starts only once the previous one is shown (the intake
                // writes the other set), and needs only CPU time before the refresh (its GPU work runs on
                // its own queue).
                const int newest = can_take_in && !renderer.intake_pending() ? find_newest() : -1;
                if (newest >= 0 && sh.slots[newest].frame_id != waiting_frame) { waiting_frame = sh.slots[newest].frame_id; waiting_since = t; }
                // ...unless it has already waited a whole refresh (taking in would never fit otherwise).
                const bool overdue = newest >= 0 && t - waiting_since > static_cast<std::int64_t>(vblank.period);
                const std::int64_t room = renderer.split() ? static_cast<std::int64_t>(2e-3 * f) : budget;
                if (newest >= 0 && (t + room < tick || overdue)) {
                    renderer.begin_intake();
                    renderer.set_intake_piece(0);
                    const double t0 = now_seconds();
                    const bool taken = take_in_start(newest);
                    if (taken && intake.sampled) {  // the rest once the samples are back (above)
                        renderer.submit_work();
                        intake_fence = renderer.intake_submitted();
                        intake_cpu_ms = (now_seconds() - t0) * 1000.0;
                        continue;
                    }
                    const bool valid = taken && take_in_finish();
                    renderer.submit_work();
                    if (valid) renderer.mark_intake_complete();
                    if (taken) {
                        intake_ms = std::clamp(0.8 * intake_ms + 0.2 * std::max<double>(renderer.last_intake_gpu_ms(), (now_seconds() - t0) * 1000.0), 2.0, 12.0);
                        if (++intakes % 600 == 0)
                            logf("game frames taken in between refreshes: %.1f ms each (smoothed)%s", intake_ms, overdue ? ", this one late" : "");
                    }
                    continue;
                }
                sleep_until(std::min(tick, t + static_cast<std::int64_t>(1e-3 * f)));  // look for new frames every ms
            }
        } else {
            last_target_vblank = 0;
        }
        wake_qpc = qpc_now();
        if (renderer.intake_pending() && renderer.show_intake()) commit_incoming();
        // The newest set the game side has handed over (App::game_intake): opened, shown, the one before let go of once the warps
        // recorded so far are past it.
        if (renderer.warp_only() && renderer.session_open(sh.session)) {
            static std::uint64_t imported = 0, imported_session = 0;
            Handoff& ho = sh.handoff;
            if (imported_session != sh.session) { imported = 0; imported_session = sh.session; }
            const int sets = int(std::clamp<std::uint32_t>(ho.sets, 1u, std::uint32_t(kHandoffSets)));
            int best = -1;
            for (int k = 0; k < sets; ++k)
                if (ho.set[k].state == kSetReady && ho.set[k].serial > imported && (best < 0 || ho.set[k].serial > ho.set[best].serial)) best = k;
            if (best >= 0) {
                HandoffSet& hs = ho.set[best];
                static Renderer::SetExport ex;
                ex = Renderer::SetExport{};
                ex.count = int(std::min<std::uint32_t>(hs.count, Renderer::kMaxSetTex));
                for (int k = 0; k < ex.count; ++k)
                    ex.tex[k] = {hs.tex[k].id, hs.tex[k].generation, nullptr, hs.tex[k].width, hs.tex[k].height, hs.tex[k].format};
                std::memcpy(ex.meta, hs.meta, sizeof(ex.meta));
                std::memcpy(ex.info, hs.info, sizeof(ex.info));
                if (renderer.import_shown(ex, sh.producer_pid, sh.session)) {
                    IngestedSource s{};
                    std::memcpy(&s, hs.source, sizeof(IngestedSource));
                    source = s;
                    source_camera = hs.camera;
                    source_basis = to_basis(hs.camera);
                    source_masked = renderer.no_warp_mask() != nullptr;
                    source_frame = hs.frame_id;
                    source_time = hs.source_time;
                    source_has_sim = (hs.flags & 1u) != 0;
                    source_motion_estimated = (hs.flags & 8u) != 0;
                    game_has_hud_layers = (hs.flags & 16u) != 0;
                    handed_mv_valid = (hs.flags & 32u) != 0;
                    handed_mv[0] = hs.mv_scale[0]; handed_mv[1] = hs.mv_scale[1];
                    g_app.model.set_camera_trusted((hs.flags & 2u) != 0);
                    g_app.model.add_source(hs.frame_id, hs.source_time, seconds(hs.taken_qpc), source_basis, hs.camera.reset != 0, now_seconds(),
                                           hs.position_epoch);
                    first_eval = true;
                    if (shown_frame != source_frame) shown_since = now_seconds();
                    shown_frame = source_frame;
                    InterlockedCompareExchange(&hs.state, kSetShown, kSetReady);
                    ++stat_sources;  // (the game's frame rate - the frame counter, the panel: each set handed over is a frame taken in)
                } else {
                    static std::uint64_t failed = 0;
                    if (++failed % 600 == 1) logf("the intake in the game: a set could not be opened (%llu so far)", static_cast<unsigned long long>(failed));
                    hs.warp_release = renderer.warp_fence_signaled();
                    InterlockedCompareExchange(&hs.state, kSetFree, kSetReady);  // (consumed all the same: never tried again)
                }
                imported = hs.serial;
                // Every other set the warp no longer reads - the one shown before, one handed over but already older - back to the game
                // side once the warps recorded so far are past it (never one being written). No state kept here: a set left Shown or
                // Ready by an earlier exe, a session before or a failed import goes back as well.
                for (int k = 0; k < sets; ++k) {
                    if (k == best) continue;
                    HandoffSet& o = ho.set[k];
                    const LONG st = o.state;
                    if (st == kSetShown || (st == kSetReady && o.serial < hs.serial)) {
                        o.warp_release = renderer.warp_fence_signaled();
                        InterlockedCompareExchange(&o.state, kSetFree, st);
                    }
                }
            }
            ho.warp_fence_value = renderer.warp_fence_completed();
        }

        if (!renderer.session_open(sh.session)) {
            held.clear(); source = {}; source_frame = 0; intake.slot = -1; incoming = {};
            if (!renderer.open_session(sh.producer_pid, sh.session, error)) {
                set_status("Waiting for game: %s", error.c_str());
                Sleep(100); continue;
            }
            logf("session %llu opened", static_cast<unsigned long long>(sh.session));
        }
        if (sh.backbuffer_width != renderer.width() || sh.backbuffer_height != renderer.height())
            renderer.resize(sh.backbuffer_width, sh.backbuffer_height);
        // (HDR switched on or off in the game, or its colour space set after its swap chain was made)
        renderer.set_output(static_cast<DXGI_FORMAT>(sh.backbuffer_format), sh.color_space);
        {
            // The overlay window should cover exactly the game's frame; a mismatch (display scaling,
            // windowed modes) would crop or offset the picture, so it is logged when it changes.
            static std::uint32_t logged_w = 0, logged_h = 0;
            const std::uint32_t cw = g_app.client_w, ch = g_app.client_h;
            if (cw && ch && (cw != logged_w || ch != logged_h)) {
                logf("overlay window %ux%u, game frame %ux%u%s", cw, ch, sh.backbuffer_width, sh.backbuffer_height,
                     cw == sh.backbuffer_width && ch == sh.backbuffer_height ? "" : " (MISMATCH)");
                logged_w = cw; logged_h = ch;
            }
        }

        PoseSettings ps;
        ps.use_mouse = settings.use_mouse != 0;
        ps.use_stick = settings.use_controller != 0;
        ps.input_paced = settings.even_pacing != 0;  // (Even pacing: the stick's turn shown evenly - PoseModel::input_paced_theta)
        ps.async_fit = true;  // (the fit runs on its own thread: tens of ms with a controller)
        ps.rotation_extrapolation = settings.rotation_extrapolation;
        ps.prediction = settings.auto_prediction == 7 ? 0.0 : settings.prediction_ms / 1000.0;  // (7: none - see predict_camera_time)
        // Auto: half a game frame, or a quarter when the game sends no HUD layers - the HUD/weapon mask
        // misses some pixels (semi-transparent HUD), and a shorter warp moves them less. A whole game frame
        // when XPAR estimates the motion from the picture itself (no DLSS or FSR): its camera cannot be
        // carried ahead of the newest frame as well (RE2: raw mouse input, ~100 mouse events a second to go
        // by), and showing the moment between the last two frames instead held the view on the camera
        // (slow wander in a replay: 11 px with a quarter, 3 px with a whole frame).
        // (camera as of now, 5: starts from Auto's choice, see the prediction below)
        const std::uint32_t fraction = settings.auto_prediction == 3 || settings.auto_prediction == 5 || settings.auto_prediction == 6
                                           ? (source_motion_estimated ? 1u : game_has_hud_layers ? 2u : 4u)
                                                                     : settings.auto_prediction;
        ps.auto_fraction = (fraction == 1 || fraction == 2 || fraction == 4) ? 1.0 / fraction : 0.0;
        ps.orbit_distance = 0.0;
        ps.use_measured_orbit = measured_orbit();
        ps.max_horizon = settings.max_horizon_ms / 1000.0;
        ps.manual_gain = settings.manual_gain != 0;
        ps.manual_gain_x = settings.manual_gain_x; ps.manual_gain_y = settings.manual_gain_y;
        ps.manual_delay = settings.manual_delay_ms / 1000.0;
        g_app.model.configure(ps);
        CURSORINFO cursor{sizeof(cursor)};
        const bool cursor_visible = GetCursorInfo(&cursor) && (cursor.flags & CURSOR_SHOWING);
        // (TestBench, the test game's script driving the mouse: the cursor is the user's, working in another window - not a menu)
        g_app.model.set_mouse_gate(!cursor_visible || g_bench_input_owned.load(std::memory_order_relaxed));
        if (settings.reset_calibration != last_reset) {
            last_reset = settings.reset_calibration;
            g_app.model.reset_fit();
            std::error_code ec; std::filesystem::remove(g_app.profile_path, ec);
            logf("calibration reset");
        }

        // Return slots whose conversion has finished on the GPU - not the one still being taken in: its second step
        // (take_in_finish) reads the slot's camera, matrices and times, and a slot given back can be rewritten by the
        // game before that (its first step done just after the refresh deadline, the second left for the next refresh).
        for (auto it = held.begin(); it != held.end();) {
            if (it->slot != intake.slot && renderer.intake_completed(it->release_value)) {
                InterlockedCompareExchange(&sh.slots[it->slot].state, kFree, kReading);
                it = held.erase(it);
            } else ++it;
        }

        // Frame generation (DLSS, FSR, XeSS - any kind): two or more images presented per rendered frame, or the
        // game calling its DLSS / FSR frame generation (where ReShade sees only the rendered frames' presents).
        // Without its images coming with the frames, the two cannot be combined (generated images would be
        // warped as if they were rendered ones): step aside and say so, and come back when it is turned off.
        if (qpc_now() - fg_window_start >= g_qpc_frequency / 2) {
            const LONG presents = sh.presents_total, frames = sh.frames_total, calls = sh.generation_calls;
            const LONG dp = presents - fg_presents, df = frames - fg_frames, dc = calls - fg_calls;
            const double window_s = double(qpc_now() - fg_window_start) / double(g_qpc_frequency);
            fg_presents = presents; fg_frames = frames; fg_calls = calls; fg_window_start = qpc_now();
            {
                const double per_frame = now_seconds() - fg_per_frame_t < 1.0 ? double(fg_per_frame) : 0.0;
                const double images = std::max(double(std::max<LONG>(dp - df, 0)), per_frame * double(std::max<LONG>(df, 0)));
                fg_gen_known = images > 0 && window_s > 0;
                fg_gen_per_s = fg_gen_known ? images / window_s : 0.0;
            }
            if (df >= 5) {  // the game is rendering (menus and loading screens present without it)
                const double ratio = double(dp) / double(df), called = double(dc) / double(df);
                if (ratio >= 1.6 || called >= 0.5) fg_votes = std::min(fg_votes + 1, 2);
                else if (ratio <= 1.25 && called < 0.1) fg_votes = std::max(fg_votes - 1, -2);
                if (!frame_generation && fg_votes >= 2) {
                    frame_generation = true;
                    logf("frame generation detected (%.1f presented images, %.1f frame generation calls per rendered frame)%s", ratio, called,
                         own_engine_on() ? "" : ": stepping aside until it is off (XPAR's own warp engine uses it)");
                } else if (frame_generation && fg_votes <= -2) {
                    frame_generation = false;
                    logf("frame generation off");
                }
            }
        }
        // With XPAR's own engine, the game's frame generation is used (its images come with the frames).
        const bool aside = generation_aside();
        // (no message while reprojection is off - the add-on takes frame generation's images only while it is
        // on - or for 2 s after it is turned back on, while they start coming again)
        if (settings.enabled && !was_enabled) enabled_since = now_seconds();
        was_enabled = settings.enabled != 0;
        const bool settling = !settings.enabled || now_seconds() - enabled_since < 2.0;
        sh.presenter.frame_generation = aside ? (settling ? 0u : 1u) : frame_generation ? 2u : 0u;
        // Frame generation off for a while: the textures its images were taken into go (video memory).
        if (renderer.has_generated() && !source.generated && !incoming.s.generated && now_seconds() - last_generated > 3.0) {
            renderer.release_generated();
            logf("frame generation: its textures released (no generated images for 3 s)");
        }
        // The game's ReShade effects on the picture (output_effects.hpp): drawn while the game has any on, its ReShade menu is closed (the
        // game draws them then) and this picture is the one on screen - the add-on switches the game's own off while they are drawn.
        if (fx_state >= 2) {
            fx.want(settings.reshade_on_output && sh.reshade_fx_active && !sh.overlay_open && g_app.visible && g_app.has_frames && !aside && !memory_aside);
            if (sh.reshade_preset_serial != fx_serial) { fx_serial = sh.reshade_preset_serial; fx.reload_preset(); }
            sh.presenter.reshade_drawn_qpc = fx.drawn_qpc();
            sh.presenter.reshade_gpu_ms = fx.gpu_ms();
            sh.presenter.reshade_state = fx.drawing() ? 3u : 2u;
            if (fx.drawing() != fx_drawing) {
                fx_drawing = fx.drawing();
                logf(fx_drawing ? "ReShade effects on the picture: drawn" : "ReShade effects on the picture: not drawn (no effect on in the game, its menu open, or the picture not shown)");
            }
        }
        // (game not in front / disabled / frame generation / video memory short: don't compete with it for the GPU)
        if (!g_app.visible || aside || memory_aside) {
            if (aside || memory_aside) g_app.has_frames = false;
            record_timeline(sh, settings);
            record_hooks(sh, now_seconds());
            // (while paused, what keeps it so - every 5 s)
            if (now_seconds() - last_pause_log > 5.0) {
                last_pause_log = now_seconds();
                const auto latest = static_cast<std::uint64_t>(sh.latest_ready_frame);
                int latest_generated = -1;
                for (const auto& m : sh.slots) if (m.frame_id == latest && m.state != kFree) latest_generated = int(m.generated);
                logf("paused: visible %d, stepped aside %d (video memory %d), reprojection %s, frame generation %d (last generated image %.1f s ago), newest frame %llu "
                     "with %d generated images, ReShade menu %s", int(g_app.visible), int(aside), int(memory_aside), settings.enabled ? "on" : "off", int(frame_generation),
                     now_seconds() - last_generated, static_cast<unsigned long long>(latest), latest_generated, sh.overlay_open ? "open" : "closed");
            }
            source_frame = sh.latest_ready_frame;
            pacing_paused = true;
            as_is_frame = 0;  // (the window may have been hidden: drawn again when it comes back)
            presented_last = true;
            Sleep(10);
            continue;
        }
        if (pacing_paused) {
            // Back from a pause (alt-tab, hidden overlay): the frame statistics and our vblank schedule are
            // stale. Start over exactly like switching the present lead off and on again.
            pacing_paused = false;
            vblank = VblankClock{};
            vblank.set_display_hz(g_app.display_mode_hz.load());
            last_target_vblank = 0;
            renderer.set_frame_latency(1);
            logf("pacing re-synchronised after a pause");
        }

        // Without pacing, the frame is taken in right here, in the refresh (paced loops take frames in
        // between refreshes, above).
        auto* list = renderer.begin_frame();
        if (!paced && !renderer.split()) {
            const int newest = find_newest();
            if (newest >= 0) take_in(newest);
        }

        const double now = now_seconds();
        bool warped = false;
        bool unmoved = false;  // own engine: the displayed camera is the frame's own, the frame is shown as it is
        double bench_held_back = 0;  // (TestBench: what this refresh drew moving things for)
        bool bench_held_between = false, bench_objects_between = false;
        Prediction applied{};
        // FrameWarp's own warp engine when chosen, or when Latewarp is not available.
        const bool own_engine = settings.warp_engine == 1 || !latewarp.ready();
        if (source.valid && settings.enabled && !settings.show_original && (!sh.overlay_open || g_always_warp) && source.has_depth) {
            // (paced: the camera as of the planned wake-up, a fixed time before the refresh it is meant for - not
            // the moment the loop got there, which varies by a fraction of a millisecond and would jitter the motion)
            const double t_camera = frame_tick && seconds(frame_tick) <= now ? seconds(frame_tick) : now;
            planned_camera_t = t_camera;
            if (settings.auto_prediction != 7) zero_offset_set = false;
            g_app.model.set_position_clock(t_camera);
            Prediction p = g_app.model.predict(t_camera);
            // Camera as of now (Auto latency 5): Auto's camera moved forward to this moment, the mouse up to now
            // through the learned model - as far as the uncovered edge allows: no more of the screen than
            // edge_limit_pct of its width beyond what Auto's own camera uncovers (bisection on the time; the
            // edge grows with it during a turn).
            // The limit is Auto's own turn away from the game's frame right now, per axis (left/right, up/down): the
            // warp may not uncover more at either edge - nor warp the scenery behind a held weapon further - than
            // Auto does, plus the extra allowed. (Against Auto's largest turn of the last 100 ms, quick back-and-forth
            // kept the limit high: "now" stayed turned that far all the time, and the weapon showed artifacts.) The
            // time ahead follows the allowed one gradually (at most 0.6 ms back / 0.25 ms forward per refresh):
            // jumping to it every refresh made the camera tremble.
            if (settings.auto_prediction == 5) {
                const double ahead = std::max(0.0, g_app.model.latency() - g_app.model.effective_prediction());
                const double sx = std::fabs(source_camera.view_to_clip[0]), sy = std::fabs(source_camera.view_to_clip[5]);
                auto edge_x = [&](const Prediction& q) { return 0.5 * std::tan(std::min(std::fabs(q.yaw), 1.4)) * sx; };
                auto edge_y = [&](const Prediction& q) { return 0.5 * std::tan(std::min(std::fabs(q.pitch), 1.4)) * sy; };
                const double extra = std::max(0.0f, settings.edge_limit_pct) / 100.0;
                const double limit_x = edge_x(p) + extra, limit_y = edge_y(p) + extra;
                auto within = [&](const Prediction& q) { return edge_x(q) <= limit_x && edge_y(q) <= limit_y; };
                double allowed = ahead;
                if (!settings.edge_unlimited && !within(g_app.model.predict(t_camera + ahead))) {
                    double lo = 0, hi = ahead;
                    for (int it = 0; it < 7; ++it) {
                        const double mid = 0.5 * (lo + hi);
                        if (within(g_app.model.predict(t_camera + mid))) lo = mid; else hi = mid;
                    }
                    allowed = lo;
                }
                now_ahead = std::clamp(now_ahead + std::clamp(allowed - now_ahead, -0.6e-3, 0.25e-3), 0.0, ahead);
                if (now_ahead > 0) p = g_app.model.predict(t_camera + now_ahead);
            } else if (settings.auto_prediction == 6) {
                // Lowest latency without edge fill: the latest camera time whose view stays between the game's last two
                // frames' cameras (per axis) - everything the warp reveals then was rendered by one of them (the older
                // one through background memory). From now back to one game frame before the newest. The time follows
                // gradually: back faster (1.5 ms per refresh, a flick's edge), forward slowly (0.25 ms).
                const double ahead = std::max(0.0, g_app.model.latency() - g_app.model.effective_prediction());
                const double frame = g_app.model.frame_interval();
                double previous[2] = {0, 0};
                g_app.model.previous_source_delta(previous);
                constexpr double kTolerance = 1e-3;  // radians (~0.06 degrees)
                auto covered = [&](const Prediction& q) {
                    const double d[2] = {q.yaw, q.pitch};
                    for (int k = 0; k < 2; ++k)
                        if (d[k] < std::min(0.0, previous[k]) - kTolerance || d[k] > std::max(0.0, previous[k]) + kTolerance) return false;
                    return true;
                };
                // (predict(t) shows the camera as of t - ahead: the oldest allowed is one frame before the newest frame)
                const double oldest = std::min(0.0, g_app.model.source_time() - (frame > 0 ? frame : 0.0) + ahead - t_camera);
                double allowed = ahead;
                const Prediction furthest = g_app.model.predict(t_camera + ahead);
                // (forward only while the camera turns: standing still everything is covered, which says nothing - the time crept up to
                // all of `ahead` in about a second, 0.25 ms a refresh, and the next turn started a whole game frame further on, with
                // the room of none: a big smear across the screen every time, in every game, while a turn kept going never had it)
                const bool turning = std::fabs(previous[0]) > kTolerance || std::fabs(previous[1]) > kTolerance ||
                                     std::fabs(furthest.yaw) > kTolerance || std::fabs(furthest.pitch) > kTolerance;
                if (!covered(furthest)) {
                    double lo = oldest, hi = ahead;
                    for (int it = 0; it < 8; ++it) {
                        const double mid = 0.5 * (lo + hi);
                        if (covered(g_app.model.predict(t_camera + mid))) lo = mid; else hi = mid;
                    }
                    allowed = lo;
                }
                // (even pacing driving the turn - PoseModel::input_paced_theta: the allowed time steps back whenever a game frame
                // carrying less game time comes - EDF6's one-tick frames - and following it took back up to 1.5 ms of the turn in
                // a refresh: a dip of a fifth of its step, now and then (2026-11-19, seq_4). So the lowest allowed time of the last
                // second, followed at most 0.1 ms a refresh either way: the pace of the turn stays the stick's; now and then a
                // sliver of edge, a fraction of a tick, may want the edge fill)
                const bool paced = g_app.model.paced_last();
                paced_allowed.emplace_back(now, allowed);
                while (!paced_allowed.empty() && paced_allowed.front().first < now - 1.0) paced_allowed.pop_front();
                if (paced) {
                    double low = allowed;
                    for (const auto& a : paced_allowed) low = std::min(low, a.second);
                    now_ahead = std::clamp(now_ahead + std::clamp(low - now_ahead, -0.1e-3, 0.1e-3), oldest, ahead);
                } else
                    now_ahead = std::clamp(now_ahead + std::clamp(allowed - now_ahead, -1.5e-3, turning ? 0.25e-3 : 0.0), oldest, ahead);
                if (now_ahead != 0) p = g_app.model.predict(t_camera + now_ahead);
            } else if (settings.auto_prediction == 7) {
                // XPAR adds no latency: the turn shown as of the present less the game's own latency - the median the XPAR row
                // under the frame counter counts against (LatencyRows), which then reads 0. Not ahead of the game's latency (5,
                // camera as of now), not behind it (the fractions; 6 in turns), whatever the frame time does: in a turn the view
                // runs past the newest frame by its age (the edge fill covers what that uncovers), and past a late frame it runs on
                // instead of falling behind (up to max_horizon). Movement is not predicted (position_at: as in every mode).
                double wait = 0;
                if (!present_waits.empty()) {
                    std::vector<double> v(present_waits.begin(), present_waits.end());
                    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
                    wait = v[v.size() / 2];
                }
                const double game_latency = g_app.model.latency_median() > 0 ? g_app.model.latency_median() : g_app.model.latency();
                const double target = wait - game_latency;  // (the camera's time against the planned wake-up)
                // (followed at most 0.1 ms a refresh: the median steps as frames come in - a jump would show as a hitch in a turn)
                if (!zero_offset_set) { zero_offset = target; zero_offset_set = true; }
                else zero_offset += std::clamp(target - zero_offset, -0.1e-3, 0.1e-3);
                p = g_app.model.predict_camera_time(t_camera + zero_offset);
                now_ahead = zero_offset + g_app.model.latency();  // (the same time, as predict(t_camera + now_ahead) asks it)
            } else {
                now_ahead = 0;
            }
            g_app.model.set_display_ahead(now_ahead);
            if (g_app.model.paced_last()) ++log_paced;
            if (settings.invert_warp) p.camera = apply_rotation(source_basis, g_app.model.world_up(), -p.yaw, -p.pitch, source_basis.pos);
            applied = p;
            const Vec3 origin = source_basis.pos;
            Mat4 projection;
            std::memcpy(projection.data(), source_camera.view_to_clip, sizeof(projection));
            auto inputs = renderer.latewarp_inputs(source, settings.use_ui_tags != 0, !own_engine);
            inputs.depth_inverted = source_camera.depth_inverted != 0;
            if (source_masked) {
                inputs.no_warp_mask = renderer.no_warp_mask();
                inputs.mask_rect = source.color_rect;
            }
            const double z_sign = view_z_sign(source_camera.view_to_clip);
            if (own_engine) {
                Mat4 m = clip_source_to_target(projection, view_matrix(source_basis, origin, z_sign), view_matrix(p.camera, origin, z_sign));
                // Frame generation (the game's own): over each frame interval, the images it generated between the
                // previous frame and this one, then the frame itself - objects one game frame late, moved by the
                // game. Each image is seen from the camera of its moment: the frame's own motion from the previous
                // frame (clipToPrevClip), taken part of the way back.
                int generated = -1;
                const double gen_interval = g_app.model.frame_interval();
                if (own_engine_on() && source.generated > 0 && gen_interval > 0) {
                    // (the image numbered for this part of the interval, or the nearest one taken: 6x keeps 3 of 5)
                    const int images = source.per_frame + 1;
                    const int wanted = int(std::floor(std::max(0.0, now - shown_since) / gen_interval * images)) + 1;
                    if (wanted < images) {
                        for (int i = 0; i < source.generated; ++i)
                            if (generated < 0 || std::abs(source.gen_index[i] - wanted) < std::abs(source.gen_index[generated] - wanted)) generated = i;
                        m = generated_to_target(source_camera.clip_to_prev_clip, 1.0 - double(source.gen_index[generated]) / images, m);
                    }
                }
                // Nothing moved since the frame (well under a hundredth of a pixel anywhere): every pixel stays
                // where it is, so there is nothing to warp. (The mask's debug tint and moving objects need the
                // warp pass.)
                unmoved = !settings.show_mask && generated < 0;
                for (int i = 0; i < 16 && unmoved; ++i) unmoved = std::fabs(m.data()[i] - (i % 5 == 0 ? 1.0f : 0.0f)) < 2e-6f;
                if (g_always_warp) unmoved = false;  // (development, AlwaysWarp: warped even so - a misfiring "nothing moved" would show)
                renderer.set_warp_splat(settings.warp_splat != 0);
                // (two shares, Settings::share_from_input: the input's part of the predicted turn on its own - the frame's
                // camera turned by it - for the warp to move each spot by its share of each part; not around an orbit)
                Mat4 m_input{};
                const bool input_part = settings.follow_share && settings.share_from_input && generated < 0 && !settings.invert_warp &&
                                        g_app.model.orbit() <= 0;
                if (input_part) {
                    // (counted from the shown frame: p.yaw/p.pitch and their input part count from the camera model's newest
                    // frame, taken in a moment before it is shown (split queues) - the shown frame's camera turned by them was a
                    // frame's turn off in that window, every game frame, and each spot moved by its share of a wrong input turn.
                    // The predicted camera's turn from the shown frame, less what is not input - the camera's own turn going on,
                    // the handoff blend - counted the same from either frame)
                    const Vec3 up = g_app.model.world_up();
                    const double shown_yaw = yaw_between(source_basis.fwd, p.camera.fwd, up);
                    const double shown_pitch = elevation(p.camera.fwd, up) - elevation(source_basis.fwd, up);
                    const CameraBasis turned = apply_rotation(source_basis, up, shown_yaw - (p.yaw - p.input_yaw),
                                                              shown_pitch - (p.pitch - p.input_pitch), source_basis.pos);
                    m_input = clip_source_to_target(projection, view_matrix(source_basis, origin, z_sign), view_matrix(turned, origin, z_sign));
                }
                // (characters carried on along their own motion - Renderer::set_warp_ahead - off: scored against the real frames
                // between the ones taken in (seq_replay FW_STRIDE), it tore characters apart - RE2 Claire's hair and hands cut by
                // blocks of the floor behind, false edges on her +36-53%; the next-frame score alone had shown it better)
                renderer.set_warp_ahead(0.0f);
                // (the held weapon at the moment the camera's position is shown for - see PoseModel::position_at. Not on the game's own
                // generated images: those show the weapon where it was at their moment already - moved again, it would go twice)
                // (and only for a first-person view: no pivot measured in the last 10 s - a third-person character moved by its own
                // motion vacated strips beside it the fill could not keep up with, RE Requiem seq_1 false edges +27%; it steps at the
                // game's rate as before)
                // (a frame known only by when it was presented: its time is late against the camera's clock, the moment stayed near a whole game
                // frame back - 0.72-0.83 on average, 0.42-0.46 with simulation times - and had not come forward when the next frame took over: the
                // weapon snapped at every game frame, Cyberpunk without DLSS strafing, 2026-10-31. There, how long the frame has been shown: from
                // a whole game frame back to none as the next one is due)
                const double interval = g_app.model.frame_interval();
                const double held_back = !source_has_sim && interval > 0 ? std::clamp(1.0 - (now_seconds() - shown_since) / interval, 0.0, 1.0) : g_app.model.position_frames_back(shown_frame);
                // (MotionReference: whatever moves with the screen, a third-person character too - see Renderer::set_motion_reference)
                static const bool motion_ref_between = GetEnvironmentVariableW(L"FW_MOTION_REF", nullptr, 0) != 0;
                const bool held_between = generated < 0 && !dev_off(settings, kDevCarried | kDevBetween) &&  // (the feature test: either category off)
                                          (motion_ref_between || !g_app.model.orbited_within(g_app.model.source_time(), 10.0));
                renderer.set_held_between(held_between, float(held_back));
                bench_held_back = held_back; bench_held_between = held_between;
                // (Settings::object_interp, A/B: what moves on its own at that moment too - Renderer::set_objects_between. The camera
                // still, the frame is no longer shown as it is while that moment lies before it: what moves in it is drawn at
                // every refresh - whether anything in the frame does move is not known here, so every such refresh is warped)
                // (not while the game's own frame generation delivers images: those show what moves at their own moments already. The real
                // frame between them shifted back as well would step unevenly, and the passes behind it would run for nothing - with it
                // everything is as before this option existed, the weapon's own shift included)
                const bool objects_between = settings.object_interp != 0 && settings.follow_share != 0 && !(own_engine_on() && source.generated > 0);
                bench_objects_between = objects_between;
                renderer.set_objects_between(objects_between ? int(std::min<std::uint32_t>(settings.object_interp, 2u)) : 0, float(held_back));  // (1 shift, 2 the two frames blended)
                // (the same for the intake in the game - it has no refresh of its own: see the game-side block, Handoff)
                sh.handoff.warp_ahead = 0.0f;
                sh.handoff.held_back = sh.handoff.objects_back = float(held_back);
                InterlockedExchange(&sh.handoff.held_between, held_between ? 1 : 0);
                InterlockedExchange(&sh.handoff.objects_between, objects_between ? LONG(std::min<std::uint32_t>(settings.object_interp, 2u)) : 0);
                // (the log, every 10 s while it is on: how many refreshes were drawn with the next frame already in the camera model
                // but not yet shown - those the moment was once counted from the wrong frame for, see PoseModel::position_frames_back)
                if (objects_between) {
                    static double told = 0;
                    static int early = 0, drawn = 0;
                    ++drawn;
                    if (g_app.model.position_frames_back() != g_app.model.position_frames_back(shown_frame)) ++early;
                    if (now_seconds() - told > 10.0) {
                        if (told > 0) logf("object interpolation: %d of %d refreshes drawn before the newest frame was shown, held back %.2f", early, drawn, held_back);
                        told = now_seconds(); early = drawn = 0;
                    }
                }
                // (...only where there is anything to draw them from - the game's motion vectors this frame, Renderer::objects_ready: on
                // by default, a game without them drew every refresh of a still camera for nothing)
                if (objects_between && generated < 0 && held_back > 0 && renderer.objects_ready()) unmoved = false;
                renderer.set_edge_dither(settings.edge_fill == 2);
                renderer.set_whole_pixels(settings.whole_pixels != 0);
                // (the no-stretch test's fill 7 - dev/PLAN_fill_visibility.md part 5: the shown frame's clip -> the camera of the last
                // refresh the warp drew, for its gap fills carried across game frames)
                static decltype(p.camera) fill_cam{};
                static bool fill_cam_ok = false;
                if (fill_cam_ok && generated < 0 && !settings.invert_warp) {
                    const Mat4 cross = clip_source_to_target(projection, view_matrix(source_basis, origin, z_sign), view_matrix(fill_cam, origin, z_sign));
                    renderer.set_fill_cross(cross.data());
                } else {
                    renderer.set_fill_cross(nullptr);
                }
                warped = unmoved || renderer.own_warp(source, settings.use_ui_tags != 0, inputs.no_warp_mask != nullptr, m.data(), inputs.depth_inverted,
                                                     settings.background_memory != 0, generated,
                                                     settings.edge_fill == 1, input_part ? m_input.data() : nullptr);
                if (!unmoved && warped) { fill_cam = p.camera; fill_cam_ok = generated < 0; }
                // Sequence recording: the first refresh drawn for each game frame shown, as drawn - and its warp's inputs, for
                // seq_replay FW_MATCH to draw it again from the clip (see Renderer::record_output)
                static std::uint64_t recorded_shown = 0, crop_serial = 0, crop_source = 0;
                const bool crop = g_rec.active && g_rec.crop;
                const std::uint32_t crop_x = (renderer.width() > SequenceRecorder::kCropW ? (renderer.width() - SequenceRecorder::kCropW) / 2 : 0),
                                    crop_y = (renderer.height() > SequenceRecorder::kCropH ? (renderer.height() - SequenceRecorder::kCropH) / 2 : 0);
                // (crop: the game frame the warp read, once - tag bit 61 - and every refresh drawn - tag bit 62 and a running number)
                if (crop && warped && !unmoved && shown_frame != crop_source &&
                    renderer.record_crop((std::uint64_t(1) << 61) | shown_frame, true, crop_x, crop_y, SequenceRecorder::kCropW, SequenceRecorder::kCropH))
                    crop_source = shown_frame;
                const std::uint64_t crop_tag = (std::uint64_t(1) << 62) | ++crop_serial;
                if (g_rec.active && warped && !unmoved && (crop || shown_frame != recorded_shown) &&
                    (crop ? renderer.record_crop(crop_tag, false, crop_x, crop_y, SequenceRecorder::kCropW, SequenceRecorder::kCropH)
                          : renderer.record_output(shown_frame))) {
                    recorded_shown = shown_frame;
                    char line[1600];
                    int len = std::snprintf(line, sizeof(line), "frame %llu since %.6f held_back %.6f held_between %d generated %d use_ui_tags %d use_mask %d "
                                            "memory %d soft_edge %d depth_inverted %d source_to_target",
                                            static_cast<unsigned long long>(shown_frame), now_seconds() - shown_since, held_back,
                                            int(generated < 0 && (motion_ref_between || !g_app.model.orbited_within(g_app.model.source_time(), 10.0))),
                                            generated, int(settings.use_ui_tags != 0), int(inputs.no_warp_mask != nullptr),
                                            int(settings.background_memory != 0), int(settings.edge_fill == 1), int(inputs.depth_inverted));
                    for (int e = 0; e < 16; ++e) len += std::snprintf(line + len, sizeof(line) - len, " %.9g", m.data()[e]);
                    len += std::snprintf(line + len, sizeof(line) - len, " input %d", int(input_part));
                    for (int e = 0; e < 16 && input_part; ++e) len += std::snprintf(line + len, sizeof(line) - len, " %.9g", m_input.data()[e]);
                    len += std::snprintf(line + len, sizeof(line) - len, " objects_between %d", objects_between ? int(std::min<std::uint32_t>(settings.object_interp, 2u)) : 0);
                    // (crop: when it was drawn, the camera's horizon, the window's corner)
                    if (crop) len += std::snprintf(line + len, sizeof(line) - len, " t %.6f horizon_ms %.4f crop %u %u", now_seconds(), applied.horizon * 1000.0, crop_x, crop_y);
                    g_rec.note_output(crop ? crop_tag : shown_frame, line);
                }
            } else {
                warped = latewarp.evaluate(list, inputs, first_eval, view_matrix(p.camera, origin, z_sign),
                                           view_matrix(source_basis, origin, z_sign), projection);
            }
            if (warped) first_eval = false;
            if (warped && settings.show_mask && inputs.no_warp_mask) renderer.tint_mask();
        }
        // Menus and loading screens often skip the game's usual frame (no DLSS call, no tags): when several
        // presents in a row bring no frame, step aside and let the game's own picture show.
        // (the ReShade menu is drawn on what the game presents, after the generated images XPAR shows were taken:
        // with them, the game's own picture is shown while it is open)
        g_app.has_frames = source.valid && sh.presents_without_frame < 3 && !(sh.overlay_open && source.generated > 0 && own_engine_on());
        // The same picture as the one presented last - this frame shown as it is again (the camera has not
        // moved, or nothing is warped), nothing drawn on it that changes: nothing to draw or present. With a still
        // camera the GPU does nothing at all between game frames.
        // (the frame counter - Settings::fps_counter: its numbers as of the last half second; a picture is presented when they
        // change, twice a second at most, even when nothing else has)
        renderer.set_fps_counter(settings.fps_counter, std::uint32_t(sh.presenter.source_fps + 0.5f), std::uint32_t(sh.presenter.output_fps + 0.5f),
                                 settings.fps_counter_scale);
        if (settings.fps_counter && settings.latency_counter) latency_rows.update(now_seconds());
        {
            // (FT: the game's frame time, from the same half-second figure as the GAME row - user 2026-11-18: the whole input to
            // screen latency shown before read as what XPAR adds)
            const float game_fps = sh.presenter.source_fps;
            renderer.set_latency_rows(settings.latency_counter != 0, game_fps >= 1.0f, game_fps >= 1.0f ? 1000.0f / game_fps : 0.0f,
                                      latency_rows.known, latency_rows.xpar);
            // ("WITH FG:" under GAME, only while the game's frame generation runs - detected, or its images coming with the
            // frames: the game's frames a second plus the images its frame generation makes - user 2026-11-18)
            const bool gen_on = frame_generation || now_seconds() - fg_per_frame_t < 1.0;
            renderer.set_generated_row(gen_on, gen_on && fg_gen_known, game_fps + float(fg_gen_per_s));
        }
        const bool as_is = !(warped && !unmoved) && !settings.overlay_debug && !settings.show_mask && g_app.has_frames && !g_rec.busy &&
                           !renderer.fps_counter_dirty();
        const bool same_picture = as_is && shown_frame && as_is_frame == shown_frame && as_is_w == renderer.width() && as_is_h == renderer.height();
        // (development, TestBench: this refresh's picture copied for the test game's scorer - BenchDoor)
        const int bench_slot = g_bench.on && !same_picture ? g_bench.arm(g_app.pid, renderer) : -1;
        const std::int64_t bench_call = qpc_now();
        if (same_picture) renderer.skip_frame(own_engine);
        // (the recording's dot: red while it records, amber while it is written out - see the blit shader)
        else renderer.finish_frame(warped && !unmoved, (settings.overlay_debug ? (warped ? 1 : 2) : 0) | (g_rec.active ? 4 : g_rec.busy ? 8 : 0), paced_last);
        if (g_bench.on && g_bench.h) {
            bench::Refresh e{};
            e.fence_value = bench_slot >= 0 ? g_bench.value : 0;
            e.slot = bench_slot;
            e.flags = (warped && !unmoved ? bench::kWarped : 0u) | (same_picture ? bench::kRepeat : 0u) |
                      (!g_app.visible || !g_app.has_frames ? bench::kNotShown : 0u) | (source_camera.estimated ? bench::kEstimated : 0u) |
                      (!same_picture && bench_slot < 0 ? bench::kNoCopy : 0u);
            if (bench_objects_between) e.flags |= bench::kObjectsBetween;
            if (bench_held_between) e.flags |= bench::kHeldBetween;
            e.qpc_present_call = bench_call;
            e.qpc_target_vblank = frame_vblank;
            e.qpc_camera = planned_camera_t > 0 ? static_cast<std::int64_t>((planned_camera_t + now_ahead) * double(g_qpc_frequency)) : 0;
            e.source_frame = shown_frame;
            e.source_qpc_present = g_bench.frame_qpc(shown_frame);
            const bool aimed = warped && !unmoved;  // (the camera the warp drew for; as it is: the frame's own)
            const CameraBasis& target = aimed ? applied.camera : source_basis;
            auto put = [](float* d, const Vec3& v) { d[0] = float(v.x); d[1] = float(v.y); d[2] = float(v.z); };
            put(e.source_pos, source_basis.pos); put(e.source_right, source_basis.right); put(e.source_up, source_basis.up); put(e.source_fwd, source_basis.fwd);
            put(e.target_pos, target.pos); put(e.target_right, target.right); put(e.target_up, target.up); put(e.target_fwd, target.fwd);
            e.frame_interval = float(g_app.model.frame_interval());
            e.held_back = aimed ? float(bench_held_back) : 0.0f;
            e.hud_source = sh.presenter.hud_source;
            e.source_qpc_model = static_cast<std::int64_t>(g_app.model.source_time() * double(g_qpc_frequency));
            e.model_latency_ms = float(g_app.model.latency() * 1000.0);
            e.display_ahead_ms = float(now_ahead * 1000.0);
            e.game_latency_ms = float((g_app.model.latency_median() > 0 ? g_app.model.latency_median() : g_app.model.latency()) * 1000.0);
            for (int k = 0; k < 2; ++k) {
                e.model_delay_ms[k] = float(g_app.model.params(k).delay * 1000.0);
                e.model_tau_ms[k] = float(g_app.model.params(k).tau * 1000.0);
            }
            e.auto_mode = std::uint32_t(settings.auto_prediction);
            const auto ps = renderer.present_stats();
            e.present_count = ps.last_present_count; e.present_refresh_count = ps.present_refresh; e.sync_refresh_count = ps.sync_refresh; e.sync_qpc = ps.sync_qpc;
            if (vblank.valid()) g_bench.h->refresh_hz_x1000 = std::uint32_t(double(g_qpc_frequency) / vblank.period * 1000.0);
            g_bench.h->hud_source = sh.presenter.hud_source;      // (the HUD cycle: where this refresh's HUD came from)
            sh.presenter.bench_relearn = g_bench.h->hud_relearn;  // (...and its asks to learn the HUD again)
            g_bench.publish(e);
        }
        presented_last = !same_picture;
        as_is_frame = as_is ? shown_frame : 0;
        as_is_w = renderer.width(); as_is_h = renderer.height();
        // Ctrl+Shift+M marks "it looks bad now" in the log. Both keys (this and Ctrl+Shift+D below) only with
        // "Record detailed diagnostics" ticked: pressed by accident, a capture freezes the game for a second.
        const bool keys_on = settings.record_diagnostics != 0;
        const bool mark_down = keys_on && (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000) && (GetAsyncKeyState('M') & 0x8000);
        const int mark = mark_down && !g_app.mark_was_down ? 1 : 0;
        g_app.mark_was_down = mark_down;
        if (mark) logf("MARK (user flagged a bad moment)");
        // Ctrl+Shift+D (development): saves the newest game frame, the warped output, the upscaler's output,
        // depth, motion vectors, the motion analysis and the masks (half-float RGBA, 8-byte header: width,
        // height) to captures\.
        const bool dump_down = keys_on && (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000) && (GetAsyncKeyState('D') & 0x8000);
        // The key keeps the current game frame's picture, depth and motion vectors on the GPU (quick), and the
        // next game frame's too; the capture itself is written on the one after, together with the two kept
        // ("prev2_", "prev_"): three consecutive game frames, and their cameras (_cameras.txt). (Reading
        // everything back and writing it stalls the presenter for about a second, so the frame after a capture
        // would be dozens of frames later.)
        auto dump_frame = [&]() {
            DumpFrame d;
            d.frame = shown_frame; d.cam = source_camera; d.s = source; d.mv_valid = mv_scale.valid;
            for (const auto& [f, t] : frame_times) if (f == shown_frame) d.time = t;
            for (int k = 0; k < 2; ++k) d.mv[k] = mv_scale.scale(k, k ? source.depth_rect.h : source.depth_rect.w);
            return d;
        };
        // (only while no newer frame is being taken in: with split queues its motion vectors would already be
        // in place of the shown frame's)
        const bool dump_now = source.valid && !renderer.intake_pending() && intake.slot < 0;
        if (dump_down && !g_app.dump_was_down && !dump_stage) dump_requested = true;
        if (dump_requested && dump_now) {
            dump_requested = false;
            renderer.stash_source(1, source.has_hudless);
            dump_frames[0] = dump_frame();
            dump_stage = 1; dump_after = shown_frame;
        } else if (dump_stage == 1 && dump_now && shown_frame != dump_after) {
            renderer.stash_source(0, source.has_hudless);
            dump_frames[1] = dump_frame();
            dump_stage = 2; dump_after = shown_frame;
            renderer.set_paths_capture(true);  // (the capture's refreshes: their warp paths too - see set_paths_capture)
        } else if (dump_stage == 2 && dump_now && shown_frame != dump_after) {
            dump_stage = 0;
            dump_frames[2] = dump_frame();
            static int captures = -1;
            const auto dir = g_app.data_dir / L"captures";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            if (captures < 0) {  // (continue after the captures already there: a new session used to overwrite them)
                captures = 0;
                for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                    const std::wstring name = entry.path().filename().wstring();
                    if (name.rfind(L"capture_", 0) == 0) captures = std::max(captures, _wtoi(name.c_str() + 8));
                }
            }
            const int n = ++captures;
            for (const auto& [which, name] : {std::pair{0, L"frame"}, std::pair{1, L"output"}, std::pair{2, L"scene"}, std::pair{3, L"depth"},
                                              std::pair{4, L"motion"}, std::pair{5, L"object"}, std::pair{6, L"mask"}, std::pair{7, L"hudscore"},
                                              std::pair{8, L"world"}, std::pair{9, L"fill"}, std::pair{10, L"prev_frame"},
                                              std::pair{11, L"prev_depth"}, std::pair{12, L"prev_motion"}, std::pair{14, L"prev_hudless"},
                                              std::pair{15, L"prev2_frame"}, std::pair{16, L"prev2_hudless"}, std::pair{17, L"prev2_depth"},
                                              std::pair{18, L"prev2_motion"}, std::pair{19, L"hudless"}, std::pair{20, L"gen0"},
                                              std::pair{21, L"gen1"}, std::pair{22, L"gen2"}, std::pair{23, L"gen0_depth"},
                                              std::pair{24, L"gen1_depth"}, std::pair{25, L"gen2_depth"}, std::pair{26, L"ui"}, std::pair{27, L"warp_mask"}, std::pair{28, L"layer"},
                                              std::pair{35, L"share"}, std::pair{39, L"paths"}, std::pair{38, L"memory"}}) {
                std::vector<std::uint16_t> px;
                std::uint32_t cw = 0, ch = 0;
                if (which == 2 && !source.has_scene) { logf("capture %d: no upscaler output this frame", n); continue; }
                if (which == 19 && !source.has_hudless) continue;
                if (which >= 20 && which <= 25 && (which - 20) % 3 >= source.generated) continue;  // (frame generation's images)
                if (which == 26 && !source.has_ui) continue;
                if (which == 38 && !settings.background_memory) { logf("capture %d: no background memory (off%s)", n, memory_guard.level >= 2 ? " - the video memory guard let it go" : ""); continue; }
                if (!renderer.read_back(which, px, cw, ch)) continue;
                const auto path = dir / (L"capture_" + std::to_wstring(n) + L"_" + name + L".f16");
                FILE* f = nullptr;
                if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
                    const std::uint32_t header[2] = {cw, ch};
                    std::fwrite(header, sizeof(header), 1, f);
                    std::fwrite(px.data(), 2, px.size(), f);
                    std::fclose(f);
                }
            }
            renderer.set_paths_capture(false);
            // Per frame (prev2, prev, current): the frame, its time, the rectangles of the picture and the depth, the
            // motion vector scale (to uv), depth_inverted, then the projection and the game's reprojection to the
            // previous frame (row vector: prev = clip * M).
            FILE* f = nullptr;
            if (_wfopen_s(&f, (dir / (L"capture_" + std::to_wstring(n) + L"_cameras.txt")).c_str(), L"w") == 0 && f) {
                static const char* const kNames[] = {"prev2", "prev", "current"};
                for (int i = 0; i < 3; ++i) {
                    const DumpFrame& d = dump_frames[i];
                    std::fprintf(f, "%s frame %llu time %.6f color_rect %u %u %u %u depth_rect %u %u %u %u mv_scale %.9g %.9g %d depth_inverted %u estimated %u hudless %d generated %d per_frame %d\n",
                                 kNames[i], static_cast<unsigned long long>(d.frame), d.time, d.s.color_rect.x, d.s.color_rect.y, d.s.color_rect.w,
                                 d.s.color_rect.h, d.s.depth_rect.x, d.s.depth_rect.y, d.s.depth_rect.w, d.s.depth_rect.h, d.mv[0], d.mv[1],
                                 int(d.mv_valid), d.cam.depth_inverted, d.cam.estimated, int(d.s.has_hudless), d.s.generated, d.s.per_frame);
                    std::fprintf(f, "%s view_to_clip", kNames[i]);
                    for (float v : d.cam.view_to_clip) std::fprintf(f, " %.9g", v);
                    std::fprintf(f, "\n%s clip_to_prev_clip", kNames[i]);
                    for (float v : d.cam.clip_to_prev_clip) std::fprintf(f, " %.9g", v);
                    std::fprintf(f, "\n");
                }
                std::fclose(f);
            }
            logf("capture %d saved: game frames %llu (prev2_), %llu (prev_), %llu", n, static_cast<unsigned long long>(dump_frames[0].frame),
                 static_cast<unsigned long long>(dump_frames[1].frame), static_cast<unsigned long long>(shown_frame));
            renderer.release_stash();  // (its copies of the earlier frames: written, not kept in video memory)
        }
        g_app.dump_was_down = dump_down;
        // Ctrl+Shift+F8 (development): starts / stops a sequence recording (see SequenceRecorder). (Not R: AMD's recording key; not P: RE2 pauses.)
        // Page Down alone does the same (one hand free for the stick - user, 2026-11-19).
        const bool page_down = keys_on && (GetAsyncKeyState(VK_NEXT) & 0x8000);  // (its clips keep the shown pictures at full size - see full_display)
        const bool record_down = page_down || (keys_on && (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000) && (GetAsyncKeyState(VK_F8) & 0x8000));
        if (record_down && !g_app.record_was_down) {
            if (!g_rec.busy) {
                wchar_t local[MAX_PATH] = {}, exe[MAX_PATH] = {};
                DWORD len = MAX_PATH;
                const std::wstring game = g_app.game_process && QueryFullProcessImageNameW(g_app.game_process, 0, exe, &len)
                                              ? std::filesystem::path(exe).stem().wstring() : g_app.base_dir.parent_path().filename().wstring();
                std::filesystem::path root = g_app.data_dir / L"recordings";
                if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) root = std::filesystem::path(local) / L"FrameWarp" / L"recordings" / game;
                char header[512];
                std::snprintf(header, sizeof(header),
                              "settings follow_share %d share_from_input %d keep_attached %d no_warp_mask %d game_hud_layers %d use_ui_tags %d "
                              "background_memory %d hold_reticles %d stretch_width %d measured_orbit %d warp_engine %d warp_splat %d edge_fill %d object_interp %d\n",
                              int(settings.follow_share), int(settings.share_from_input), int(settings.keep_attached), int(settings.no_warp_mask),
                              int(settings.game_hud_layers), int(settings.use_ui_tags), int(settings.background_memory), int(settings.hold_reticles),
                              int(settings.stretch_width), int(measured_orbit()), int(settings.warp_engine), int(settings.warp_splat), int(settings.edge_fill), int(settings.object_interp));
                g_rec.crop = page_down;
                g_rec.start(renderer, root, header);
                logf("sequence recording started: %ls", g_rec.dir.c_str());
            } else if (g_rec.active) {
                g_rec.active = false;
                logf("sequence recording stopped (key): writing it out");
            }
        }
        g_app.record_was_down = record_down;
        if (g_rec.active && now_seconds() - g_rec.started > SequenceRecorder::kRecMaxSeconds) g_rec.active = false;
        if (rec(g_app.csv_outputs)) {
            const auto tm = renderer.last_timing();
            const auto pstats = renderer.present_stats();
            // (the displayed camera too: position and forward, in the game's world; and the orbit pivot - the distance the turn
            // is predicted around, the one measured, the one the recent turns agree on - see PoseModel::orbit)
            const auto& dc = applied.camera;
            wr(g_app.csv_outputs, "%lld,%llu,%d,%.6f,%.6f,%.4f,%.3f,%d,%lld,%lld,%lld,%u,%u,%u,%u,%lld,%ld,%lld,%.4f,%.4f,%.4f,%.6f,%.6f,%.6f,%.4f,%.4f,%.4f,%.4f,%.4f\n",
                         qpc_now(), static_cast<unsigned long long>(source_frame), same_picture ? 2 : int(warped), applied.yaw, applied.pitch,
                         applied.horizon * 1000.0, renderer.last_gpu_ms(), mark, tm.submit, tm.gpu_start, tm.gpu_end, pstats.last_present_count,
                         pstats.present_count, pstats.present_refresh, pstats.sync_refresh, pstats.sync_qpc, static_cast<long>(pstats.hr), wake_qpc,
                         dc.pos.x, dc.pos.y, dc.pos.z, dc.fwd.x, dc.fwd.y, dc.fwd.z, g_app.model.orbit(), g_app.model.learned_orbit(),
                         g_app.model.consistent_orbit(), g_app.model.orbit_side(), g_app.model.orbit_lift());
        }
        record_timeline(sh, settings);
        renderer.set_log_stamps(diag());  // (timestamps read back for the log alone: none without diagnostics)
        // (a refresh: a present, or with pacing a refresh that keeps the same picture - not the 1 ms polls of the
        // unpaced loop while nothing changes)
        if (!same_picture || paced_last) ++stat_frames;
        present_call_ms += renderer.last_present_call_ms();
        {
            const auto ps = renderer.present_stats();
            if (!same_picture && warped && ps.last_present_count) {
                const double camera_t = g_app.model.source_time() + applied.horizon;
                lat_behind.push_back((now - camera_t) * 1000.0);
                shown_presents[ps.last_present_count % 64] = {ps.last_present_count, now_seconds(), camera_t, false, frame_vblank};
                if (planned_camera_t > 0) {  // (Auto latency 7: from the planned wake-up to the present)
                    const double wait = now_seconds() - planned_camera_t;
                    if (wait >= 0 && wait < 0.05) present_waits.push_back(wait);
                    while (present_waits.size() > 120) present_waits.pop_front();
                }
                if (ps.hr == S_OK && ps.present_count && ps.last_present_count >= ps.present_count)
                    lat_queued.push_back(double(ps.last_present_count - ps.present_count));
            }
            if (!same_picture && frame_tick) { planned[planned_at] = {renderer.last_submit_qpc(), frame_tick}; planned_at = (planned_at + 1) % 16; }
            // GPU timing comes back a few frames later: matched with its frame's planned wake-up by submit time.
            const auto tm = renderer.last_timing();
            if (tm.valid && tm.submit != timing_seen) {
                timing_seen = tm.submit;
                for (const auto& pf : planned)
                    if (pf.submit == tm.submit && tm.gpu_end > pf.tick) {
                        auto_lead.ready.push_back(double(tm.gpu_end - pf.tick) * 1000.0 / double(g_qpc_frequency));
                        break;
                    }
            }
            // Presents replaced before they were shown (more presents than refreshes showing them between two
            // statistics): with the newest frame shown at each refresh, a frame that missed its refresh.
            if (ps.hr == S_OK && ps.present_count && ps.present_count != auto_lead.stat_count) {
                if (auto_lead.stat_count && ps.present_count > auto_lead.stat_count && ps.present_refresh > auto_lead.stat_refresh) {
                    const UINT presents = ps.present_count - auto_lead.stat_count, refreshes = ps.present_refresh - auto_lead.stat_refresh;
                    if (presents > refreshes && presents - refreshes < 8) auto_lead.late += static_cast<int>(presents - refreshes);
                }
                auto_lead.stat_count = ps.present_count; auto_lead.stat_refresh = ps.present_refresh;
            }
            if (ps.hr == S_OK && ps.sync_qpc && ps.present_count) {
                auto& e = shown_presents[ps.present_count % 64];
                if (e.count == ps.present_count && !e.done) {
                    e.done = true;
                    const double screen_t = seconds(ps.sync_qpc);
                    if (screen_t >= e.present_t && screen_t - e.present_t < 0.25) {
                        lat_display.push_back((screen_t - e.present_t) * 1000.0);
                        lat_age.push_back((screen_t - e.camera_t) * 1000.0);
                        if (settings.fps_counter && settings.latency_counter && g_app.model.latency_median() > 0)
                            latency_rows.add(now_seconds(), (e.present_t - e.camera_t - g_app.model.latency_median()) * 1000.0);
                    }
                    if (e.target && vblank.period > 0) {
                        const long long r = std::llround(double(ps.sync_qpc - e.target) / vblank.period);
                        if (r >= 0 && r < 8) {
                            ++auto_lead.refreshes[r]; ++auto_lead.matched;
                            // Late (a missed refresh): shown a refresh later than the present just before it.
                            if (auto_lead.prev_count + 1 == ps.present_count && r > auto_lead.prev_r) ++auto_lead.late;
                            auto_lead.prev_count = ps.present_count; auto_lead.prev_r = int(r);
                        }
                    }
                }
            }
            // Once a second of matched presents: the usual refresh count, and the lead from the warp's measured time.
            if (auto_lead.matched >= 120) {
                int mode = 0;
                for (int k = 1; k < 8; ++k) if (auto_lead.refreshes[k] > auto_lead.refreshes[mode]) mode = k;
                if (auto_lead.usual >= 0)
                    auto_lead.margin_ms = auto_lead.late ? std::min(auto_lead.margin_ms + (auto_lead.late > 2 ? 0.5 : 0.25), 4.0)
                                                         : std::max(auto_lead.margin_ms - 0.05, 0.5);
                // (the usual count only from a window that mostly agrees: one of mostly late frames would hide them)
                if (auto_lead.usual < 0 || auto_lead.refreshes[mode] * 10 >= auto_lead.matched * 9) auto_lead.usual = mode;
                if (auto_lead.ready.size() >= 60) {
                    auto& v = auto_lead.ready;
                    const std::size_t k = std::min(v.size() - 1, v.size() * 99 / 100);
                    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
                    auto_lead.target_ms = std::clamp(v[k] + auto_lead.margin_ms, 1.0, 8.0);
                    v.clear();
                }
                auto_lead.late_logged += auto_lead.late; auto_lead.matched_logged += auto_lead.matched;
                std::fill(std::begin(auto_lead.refreshes), std::end(auto_lead.refreshes), 0);
                auto_lead.matched = auto_lead.late = 0;
            }
        }
        log_present_call_max = std::max(log_present_call_max, double(renderer.last_present_call_ms()));

        {
            const auto notes = renderer.take_notes();
            for (const auto& note : notes) logf("%s", note.c_str());
            MotionFit fit;
            const bool have_fit = renderer.take_motion_fit(fit);
            if (have_fit && rec(g_app.csv_motion)) {
                // How well the game's motion vectors match the camera motion computed from depth (1: exactly, for
                // the static scene), with the locked scale; a frame whose depth does not belong to its picture
                // drops here. (Fits come back a few frames later, each with its own frame.)
                const std::uint64_t f = fit.frame;
                double agree[2] = {-1, -1};
                for (int k = 0; k < 2 && mv_scale.valid; ++k) {
                    const double sc = mv_scale.scale(k, k ? source.depth_rect.h : source.depth_rect.w);
                    if (fit.cc[k] > 0) agree[k] = 1.0 - (sc * sc * fit.gg[k] - 2 * sc * fit.gc[k] + fit.cc[k]) / fit.cc[k];
                }
                // camera_fit: how much of the camera's motion the motion vectors explain at their best scale
                // (needs no locked scale; -1: the camera stood still), see camera_check.hpp.
                double camera_fit = -1;
                if (!CameraCheck::quality(fit.gc, fit.gg, fit.cc, fit.samples, camera_fit)) camera_fit = -1;
                wr(g_app.csv_motion, "%lld,%llu,%.0f,%.4f,%.4f,%.4f,%u,%u,%.4f\n", qpc_now(), static_cast<unsigned long long>(f), fit.samples,
                             fit.samples > 0 ? fit.moving / fit.samples : 0.0, agree[0], agree[1], source.depth_rect.w, source.depth_rect.h,
                             camera_fit);
            }
            if (have_fit) learn_from_fit(fit);
            vram.poll(now, notes.empty() ? nullptr : "texture change");
            sh.presenter.vram_pressure = vram.pressure_until >= now ? 1u : 0u;
            sh.presenter.vram_adapter_mb = float(vram.total_mb); sh.presenter.vram_adapter_size_mb = float(vram.size_mb);
            sh.presenter.vram_own_mb = float(vram.own_mb); sh.presenter.vram_budget_mb = float(vram.budget_mb);
        }
        if (now - stat_start >= 0.5) {
            const HRESULT removed = renderer.device_removed_reason();
            {  // (a wait for the GPU that ran out over a second: its command allocator replaced, not reset - see Renderer::reset_allocator)
                static std::uint64_t replaced_logged = 0;
                if (renderer.allocators_replaced() != replaced_logged) {
                    replaced_logged = renderer.allocators_replaced();
                    logf("GPU work still running after the wait for it ran out: command allocator replaced (%llu so far)", static_cast<unsigned long long>(replaced_logged));
                }
                static std::uint64_t unallocated_logged = 0;
                if (renderer.intakes_unallocated() != unallocated_logged) {
                    unallocated_logged = renderer.intakes_unallocated();
                    logf("game frame left out: a texture it needs could not be made - GPU memory full? (%llu so far)",
                         static_cast<unsigned long long>(unallocated_logged));
                }
                static unsigned peak_logged = 0;  // (the most descriptor copies one command list used: logged as it doubles)
                if (renderer.bank_peak() >= 1024 && renderer.bank_peak() >= 2 * peak_logged) {
                    peak_logged = renderer.bank_peak();
                    logf("descriptor tables: at most %u copies in one command list so far (a bank holds 16384)", peak_logged);
                }
                static std::uint64_t overflows_logged = 0;
                if (renderer.bank_overflows() != overflows_logged) {
                    overflows_logged = renderer.bank_overflows();
                    logf("descriptor tables: a command list used more than its bank holds (%llu so far, most %u)",
                         static_cast<unsigned long long>(overflows_logged), renderer.bank_peak());
                }
            }
            if (removed != S_OK && !device_loss_logged) {
                logf("GPU DEVICE LOST: reason 0x%08lX - presenter exits; use 'Start presenter' in the ReShade panel",
                     static_cast<unsigned long>(removed));
                device_loss_logged = true;
                // Nothing on a lost device ever completes: release the game's frames and leave without
                // touching the GPU again (device/NGX teardown can block on a lost device).
                for (const auto& entry : held) InterlockedCompareExchange(&sh.slots[entry.slot].state, kFree, kReading);
                sh.presenter.pid = 0;
                g_files.flush_now();
                if (g_app.in_process) {  // (in the game: end the presenter, never the game)
                    g_app.running = false;
                    PostThreadMessageW(g_app.ui_thread, WM_QUIT, 0, 0);
                    for (;;) Sleep(1000);  // (nothing on a lost device completes: no teardown)
                }
                ExitProcess(0);
            }
            auto& st = sh.presenter;
            st.latewarp = latewarp.ready() ? 2u : 1u;
            st.output_fps = float(stat_frames / (now - stat_start));
            st.source_fps = float(stat_sources / (now - stat_start));  // (over the window: one interval alone swings from 7 to 35 ms in Enshrouded)
            st.warp_gpu_ms = renderer.last_gpu_ms();
            st.source_age_ms = source.valid ? float((now - source_time) * 1000.0) : 0.0f;
            const auto &px = g_app.model.params(0), &py = g_app.model.params(1);
            st.gain_x = float(g_app.model.gain(0)); st.gain_y = float(g_app.model.gain(1));
            st.delay_ms = float(px.delay * 1000.0);
            st.tau_x_ms = float(std::max(0.0, px.tau) * 1000.0); st.tau_y_ms = float(std::max(0.0, py.tau) * 1000.0);  // (kNoSmoothing shown as 0)
            st.latency_ms = float(g_app.model.latency() * 1000.0);
            st.orbit_cm = float(g_app.model.consistent_orbit());
            st.orbit_in_use = measured_orbit() && g_app.model.orbit() > 0;
            st.frame_interval_ms = float(g_app.model.frame_interval() * 1000.0);
            st.effective_prediction_ms = float(g_app.model.effective_prediction() * 1000.0);
            st.mv_scale_x = mv_scale.valid ? float(mv_scale.scale(0, source.depth_rect.w)) : 0.0f;
            st.mv_scale_y = mv_scale.valid ? float(mv_scale.scale(1, source.depth_rect.h)) : 0.0f;
            if (renderer.warp_only()) {  // (the game side's, with the set shown - see the import)
                st.mv_scale_x = handed_mv_valid ? handed_mv[0] : 0.0f;
                st.mv_scale_y = handed_mv_valid ? handed_mv[1] : 0.0f;
            }
            st.mv_fit_quality = float(mv_scale.quality);
            st.moving_fraction = float(mv_scale.moving_fraction);
            // What the presenter costs the GPU (shared with the game), every 10 s.
            // (the feature test changed: the lines now, for the time before the change - each block of lines one state alone)
            if (diag() && (now - last_usage_log >= 10.0 || g_feature_flush)) {
                const std::uint32_t features = g_feature_flush ? g_features_before : g_features_off;
                if (g_feature_flush)
                    logf("feature test: the lines below are the last %.1f s, with %s", last_usage_log > 0 ? now - last_usage_log : 0.0,
                         feature_names(features).c_str());
                const Renderer::GpuUsage u = renderer.take_gpu_usage();
                {
                    const auto hs = renderer.take_held_stats();
                    logf("held weapon between game frames: %u of %u warps moved it (%.2f game frames back on average) | not: off %u, "
                         "no motion texture %u, no mask %u, at the newest frame %u | its motion measured on %u game frames",
                         hs.shifted, hs.warps, hs.shifted ? hs.back / hs.shifted : 0.0, hs.off, hs.no_texture, hs.no_mask, hs.at_zero, hs.sums);
                }
                const double span = last_usage_log > 0 ? now - last_usage_log : 0.0;
                last_usage_log = now;
                // (the HUD/masks/motion part of it, pass by pass)
                const Renderer::PassTimes pt = renderer.take_pass_times();
                if (pt.frames) {
                    const double k = 1.0 / pt.frames;
                    logf("game frame GPU by pass (ms, %u frames): motion analysis %.2f, moving objects / generated images %.2f, HUD %.2f, "
                         "character/weapon + stretch %.2f, mask %.2f, background memory %.2f", pt.frames, pt.ms[Renderer::kPassAnalyze] * k,
                         pt.ms[Renderer::kPassObjects] * k, pt.ms[Renderer::kPassHud] * k, pt.ms[Renderer::kPassCharacter] * k,
                         pt.ms[Renderer::kPassMask] * k, pt.ms[Renderer::kPassMemory] * k);
                }
                if (pt.warps) {
                    const double k = 1.0 / pt.warps;
                    logf("refresh warp GPU by pass (ms, %u refreshes): claims %.2f, plain pixels (2x2) %.2f, the rest / full warp %.2f",
                         pt.warps, pt.ms[Renderer::kPassWarpClaim] * k, pt.ms[Renderer::kPassWarpLean] * k, pt.ms[Renderer::kPassWarpRest] * k);
                }
                const auto subs = renderer.take_submissions();
                const std::uint32_t quiet = renderer.take_quiet_skips();
                if (span > 0) logf("GPU submissions: %.1f/s on the refresh queue, %.1f/s on the intake queue | refreshes with nothing new sent nothing: %.1f/s", subs[0] / span, subs[1] / span, quiet / span);
                if (span > 0 && (u.intakes || u.warps)) {
                    const double n = std::max<double>(1, u.split);
                    logf("presenter GPU: %.0f%% of the time | game frames %.1f/s, %.2f ms each (reaching the game's textures %.2f, depth+motion %.2f, "
                         "colour copies %.2f, HUD/masks/motion %.2f) | refreshes %.1f/s drawn (%.2f ms each), %.1f/s with nothing new (not drawn)",
                         (u.intake_ms + u.warp_ms) / (span * 10.0), u.intakes / span, u.intakes ? u.intake_ms / u.intakes : 0.0,
                         u.access_ms / n, u.depth_ms / n, u.colour_ms / n, u.rest_ms / n, u.warps / span, u.warps ? u.warp_ms / u.warps : 0.0,
                         u.skipped / span);
                    if (features) logf("feature test: %s", feature_names(features).c_str());
                    // (what the presenter's video memory holds, once a minute)
                    static int memory_reports = 0;
                    if (memory_reports++ % 6 == 0) logf("presenter memory: %s", renderer.memory_report().c_str());
                    // (one line per candidate: the whole report is longer than a log line)
                    if (const std::string learn = renderer.hud_learn_report(); !learn.empty())
                        for (std::size_t at = 0; at < learn.size();) {
                            std::size_t end = learn.find(" | ", at);
                            if (end == std::string::npos) end = learn.size();
                            if (end > at) logf("HUD learning: %s%s", at ? "  " : "", learn.substr(at, end - at).c_str());
                            at = end + 3;
                        }
                    if (renderer.intake_gate() && renderer.split()) logf("intake between the warps: %s", renderer.intake_gate_report().c_str());
                }
                if (g_feature_flush) {
                    logf("feature test: from now %s", feature_names(g_features_off).c_str());
                    g_feature_flush = false;
                }
            }
            {
                LARGE_INTEGER qf; QueryPerformanceFrequency(&qf);
                st.display_hz = vblank.period > 0 ? float(double(qf.QuadPart) / vblank.period) : 0.0f;
            }
            st.fit_quality_x = float(px.quality); st.fit_quality_y = float(py.quality);
            {
                // (the camera model, when it changes notably: gain by a fifth, quality by 0.1)
                static double logged[4] = {0, 0, -1, -1};
                auto changed = [](double a, double b) { return (a == 0) != (b == 0) || (a != 0 && std::fabs(b / a - 1.0) > 0.2); };
                if (changed(logged[0], px.gain) || changed(logged[1], py.gain) || std::fabs(logged[2] - px.quality) > 0.1 ||
                    std::fabs(logged[3] - py.quality) > 0.1) {
                    // (smoothing "none": kNoSmoothing - the camera by the input alone; 0 ms: the previous turn carried on, the input on top)
                    auto smooth = [](double tau) { char b[24]; if (tau < 0) std::snprintf(b, sizeof(b), "none"); else std::snprintf(b, sizeof(b), "%.0f ms", tau * 1000.0); return std::string(b); };
                    logf("camera model: yaw gain %.4g (quality %.2f, smoothing %s, delay %.0f ms), pitch gain %.4g (quality %.2f, smoothing %s, delay %.0f ms)",
                         px.gain, px.quality, smooth(px.tau).c_str(), px.delay * 1000.0, py.gain, py.quality, smooth(py.tau).c_str(), py.delay * 1000.0);
                    logged[0] = px.gain; logged[1] = py.gain; logged[2] = px.quality; logged[3] = py.quality;
                }
            }
            st.controller = g_app.controller ? 1u : 0u;
            st.stick_gain_x = float(px.stick_gain); st.stick_gain_y = float(py.stick_gain);
            st.stick_power_x = float(px.stick_power); st.stick_power_y = float(py.stick_power);
            st.calibrated_x = px.fitted; st.calibrated_y = py.fitted;
            st.frames_presented += stat_frames; st.sources_consumed += stat_sources;
            st.heartbeat_qpc = qpc_now();
            if (!source.valid) set_status("Waiting for frames (need Streamline tags + camera constants)");
            else if (!latewarp.ready()) set_status("Latewarp unavailable: %s", latewarp.status().c_str());
            else if (!source.has_depth) set_status("No depth tag from the game: showing unwarped frames");
            else set_status("%s | queue %s, process %s | HUD split %s | mouse %s | %s", warped ? "warping" : "passthrough", renderer.queue_priority(), g_gpu_priority,
                            (source.has_hudless && source.has_ui) ? "yes" : "no",
                            !g_app.model.mouse_gate() ? "cursor visible (ignored)" : g_app.model.camera_follows_mouse() ? "camera" : "camera not following (ignored)", latewarp.status().c_str());
            {
                // Held back from outside: under 80% of the refresh rate, and the presents themselves took more
                // than half of each output frame's time - for 3 s in a row (6 windows); cleared the same way.
                const double span_ms = (now - stat_start) * 1000.0;
                const bool capped = st.display_hz > 1.0f && stat_frames >= 2 && st.output_fps < 0.8f * st.display_hz &&
                                    present_call_ms > 0.5 * span_ms;
                capped_windows = capped ? std::min(capped_windows + 1, 12u) : (capped_windows > 6 ? 6u : capped_windows > 0 ? capped_windows - 1 : 0u);
                const std::uint32_t before = st.outside_cap_fps;
                st.outside_cap_fps = capped_windows >= 6 ? std::max(1u, std::uint32_t(st.output_fps + 0.5f)) : 0u;
                if (!before && st.outside_cap_fps)
                    logf("output held at %u fps from outside XPAR (the presents themselves are held: a frame rate cap of the graphics driver?)", st.outside_cap_fps);
                else if (before && !st.outside_cap_fps)
                    logf("output no longer held from outside XPAR");
                log_swap_wait_ms += swap_wait_ms; log_present_call_ms += present_call_ms; log_presents += stat_frames;
                swap_wait_ms = present_call_ms = 0;
                if (now - log_since >= 5.0) {
                    auto median = [](std::vector<double>& v) {
                        if (v.empty()) return 0.0;
                        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
                        return v[v.size() / 2];
                    };
                    st.lat_behind_ms = float(median(lat_behind)); st.lat_display_ms = float(median(lat_display));
                    st.lat_age_ms = float(median(lat_age));
                    st.presents_queued = lat_queued.empty() ? 0.0f : float(median(lat_queued));
                    st.present_lead_ms = paced_last ? float(settings.present_lead_auto ? auto_lead.lead_ms : settings.present_lead_ms) : 0.0f;
                    if (!lat_behind.empty())
                        logf("latency: game %.1f ms (input to frame, p90) | displayed camera %.1f ms behind when rendered | present to screen %.1f ms "
                             "| camera age on screen %.1f ms (medians; %zu presents matched) | present lead %.2f ms (%s, margin %.2f) | "
                             "presents queued %.1f | late %d of %d (usual: shown %d refreshes after the target vblank)",
                             g_app.model.latency() * 1000.0, st.lat_behind_ms, st.lat_display_ms, st.lat_age_ms, lat_age.size(), st.present_lead_ms,
                             settings.present_lead_auto ? "automatic" : "manual", auto_lead.margin_ms, st.presents_queued, auto_lead.late_logged,
                             auto_lead.matched_logged, auto_lead.usual);
                    {
                        const auto& hk = sh.hooks;
                        if (sh.settings.frame_cap && hk.cap_reflex) logf("prevent GPU queueing: standing aside, the game's NVIDIA Reflex is on");
                        else if (sh.settings.frame_cap && hk.cap_gpu_bound)
                            logf("prevent GPU queueing: the GPU is the limit - one frame queued at most (unless QueueLimit=0) | game %.1f fps | GPU done %.1f ms after the game's present | queued %.0f%%",
                                 hk.cap_game_fps, hk.cap_present_to_done_ms, hk.cap_queued_pct);
                        else if (hk.cap_active)
                            logf("prevent GPU queueing: game held to %.1f fps (now %.1f fps) | GPU done %.1f ms after the game's present, %.1f ms after its frame start | held %.1f ms per frame | queued %.0f%%",
                                 hk.cap_fps, hk.cap_game_fps, hk.cap_present_to_done_ms, hk.cap_start_to_done_ms, hk.cap_wait_ms, hk.cap_queued_pct);
                    }
                    lat_behind.clear(); lat_display.clear(); lat_age.clear(); lat_queued.clear();
                    auto_lead.late_logged = auto_lead.matched_logged = 0;
                    const double span = now - log_since;
                    logf("refresh loop: %.1f presents/s | per present: Present call %.2f ms (max %.1f), swapchain wait %.2f ms | display %.1f Hz",
                         log_presents / span, log_presents ? log_present_call_ms / log_presents : 0.0, log_present_call_max,
                         log_presents ? log_swap_wait_ms / log_presents : 0.0, st.display_hz);
                    if (log_paced)
                        logf("even pacing: the stick's turn shown evenly on %.0f%% of presents", 100.0 * double(log_paced) / std::max(1.0, double(log_presents)));
                    log_paced = 0;
                    log_swap_wait_ms = log_present_call_ms = log_present_call_max = 0; log_presents = 0; log_since = now;
                }
            }
            record_hooks(sh, now);
            stat_frames = stat_sources = 0; stat_start = now;
            if (now - last_profile_save > 10.0) { save_profile(); last_profile_save = now; }
        }
    }
    renderer.wait_idle();
    // (a recording's collector reads the renderer: done with it before the renderer goes - the clip is still written out)
    g_rec.active = false;
    for (int i = 0; i < 2000 && g_rec.collecting; ++i) Sleep(1);
    for (const auto& entry : held) InterlockedCompareExchange(&sh.slots[entry.slot].state, kFree, kReading);
    save_profile();
    latewarp.shutdown();
}

// The refresh rate of the display a window is on, as its current mode has it (exact: 119.88 Hz is 120000/1001),
// from the display configuration; the whole-hertz value of the display settings if that is not available.
double display_refresh_hz(HMONITOR monitor) {
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!monitor || !GetMonitorInfoW(monitor, &mi)) return 0;
    UINT32 path_count = 0, mode_count = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) == ERROR_SUCCESS) {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr) == ERROR_SUCCESS) {
            for (UINT32 i = 0; i < path_count; ++i) {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
                source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                source.header.size = sizeof(source);
                source.header.adapterId = paths[i].sourceInfo.adapterId;
                source.header.id = paths[i].sourceInfo.id;
                if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || wcscmp(source.viewGdiDeviceName, mi.szDevice) != 0) continue;
                const auto& r = paths[i].targetInfo.refreshRate;
                if (r.Numerator && r.Denominator) return double(r.Numerator) / double(r.Denominator);
            }
        }
    }
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1) return double(dm.dmDisplayFrequency);
    return 0;
}

void follow_game_window() {
    // The display's refresh rate: read again when the game is on another display, and every second (a mode change).
    {
        const HMONITOR monitor = MonitorFromWindow(g_app.game, MONITOR_DEFAULTTONEAREST);
        const double now = now_seconds();
        if (monitor != g_app.display_monitor || now - g_app.display_checked >= 1.0) {
            const double hz = display_refresh_hz(monitor);
            const double before = g_app.display_mode_hz.load();
            if (std::fabs(hz - before) > 1e-3) logf("display refresh rate: %.3f Hz (its current mode)%s", hz, hz > 0 ? "" : " - not known: measured from the presents");
            g_app.display_mode_hz = hz;
            g_app.display_monitor = monitor;
            g_app.display_checked = now;
        }
    }
    HWND game = g_app.game;
    const bool alive = IsWindow(game) != FALSE;
    RECT rc{};
    POINT origin{0, 0};
    bool show = alive && !IsIconic(game) && g_app.shared->settings.enabled && GetClientRect(game, &rc) && ClientToScreen(game, &origin);
    const HWND fg = GetForegroundWindow();
    // (development - dev/handoff_e2e, FW_SHOW_UNFOCUSED=1: shown whatever is in front)
    static const bool show_unfocused = GetEnvironmentVariableW(L"FW_SHOW_UNFOCUSED", nullptr, 0) != 0;
    // (TestBench - only the XPAR test game has it: shown with the game behind other windows too, from the start - a bench runs in
    // the background, and a game started by a background batch never gets the focus; click-through and never activated as always)
    show = show && (fg == game || fg == g_app.overlay || show_unfocused || g_bench.on);
    g_app.visible = show;
    // Never cover the game until we actually have frames to show (avoids a black overlay).
    if (show && g_app.has_frames && !g_app.shadow && !g_app.game_intake) {  // (the shadow intake works while the game is in front, never shown)
        const int w = rc.right - rc.left, h = rc.bottom - rc.top;
        SetWindowPos(g_app.overlay, HWND_TOPMOST, origin.x, origin.y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        g_app.client_w = static_cast<std::uint32_t>(w); g_app.client_h = static_cast<std::uint32_t>(h);
    } else if (IsWindowVisible(g_app.overlay)) {
        ShowWindow(g_app.overlay, SW_HIDE);
    }
}

void take_mouse(std::int64_t q, long dx, long dy);
// (TestBench: the test game's scripted mouse moves, from the bench header - see shared/test_bench.hpp; not from Windows)
void bench_input_thread() {
    const std::wstring base = L"Local\\XPAR_Bench_" + std::to_wstring(g_app.pid);
    HANDLE signal = CreateEventW(nullptr, FALSE, FALSE, (base + L"_input").c_str());
    HANDLE map = nullptr;
    const bench::Header* h = nullptr;
    std::int64_t taken = 0;
    while (g_app.running) {
        if (signal) WaitForSingleObject(signal, 50); else Sleep(5);
        if (!h) {
            map = OpenFileMappingW(FILE_MAP_READ, FALSE, base.c_str());
            if (map) h = static_cast<const bench::Header*>(MapViewOfFile(map, FILE_MAP_READ, 0, 0, sizeof(bench::Header)));
            if (!h) continue;
        }
        const bool owned = h->input_owner == 1;
        if (owned != g_bench_input_owned.load()) {
            g_bench_input_owned = owned;
            logf(owned ? "test bench: the test game's script drives the mouse (Windows' mouse not taken; shown while the game is behind other windows)"
                       : "test bench: the mouse from Windows again");
        }
        const std::int64_t n = h->mouse_written;
        if (n - taken > bench::kMouseRing) taken = n - bench::kMouseRing;
        for (; taken < n; ++taken) {
            const auto& e = h->mouse[taken % bench::kMouseRing];
            if (owned) take_mouse(e.qpc, e.dx, e.dy);
        }
    }
    if (h) UnmapViewOfFile(h);
    if (map) CloseHandle(map);
    if (signal) CloseHandle(signal);
}

void take_mouse(std::int64_t q, long dx, long dy) {
    // (not while the ReShade menu has the mouse: the game's camera does not move then)
    if (!g_app.shared || !g_app.shared->overlay_open) g_app.model.mouse.add(seconds(q), dx, dy);
    if (rec(g_app.csv_mouse)) wr(g_app.csv_mouse, "%lld,%ld,%ld\n", q, dx, dy);
}

// (2.2 Phase 0, development: inside the game the raw mouse is read by a small process of its own -
// FrameWarpPresenter.exe --mouse-for <pid> - since raw input is one registration per process and ours would take the
// game's; it hands the events over in this ring, signalling the event after each)
struct MouseRing {
    struct Event { std::int64_t qpc; std::int32_t dx, dy; };
    static constexpr std::uint32_t kSize = 4096;
    volatile LONG64 written;
    Event events[kSize];
};
std::wstring mouse_ring_name(DWORD pid) { return L"Local\\FrameWarpMouse_" + std::to_wstring(pid); }
std::wstring mouse_event_name(DWORD pid) { return L"Local\\FrameWarpMouseEvent_" + std::to_wstring(pid); }

// The presenter's own process blocked for good (not inside the game - there the game's process would go with it): logged,
// and the process ends, so its window no longer covers the game with a frozen picture. The add-on starts the presenter once a
// game session (g_presenter_launched): the game runs on as it is. Seen twice in AC6, 2026-11-11: the Steam overlay, injected
// into the presenter, waited inside its hook on the presenter's Present forever - the refresh stopped a few seconds in, and
// after the game closed the presenter waited for its render thread for ever too.
[[noreturn]] void give_up(const char* why) {
    logf("the presenter gave up: %s (the Steam overlay %s in this process) - it ends here; the game shows as it is", why,
         GetModuleHandleW(L"gameoverlayrenderer64.dll") ? "is" : "is not");
    if (g_app.shared) g_app.shared->presenter.pid = 0;
    g_files.stop();
    if (g_app.log) std::fflush(g_app.log);
    TerminateProcess(GetCurrentProcess(), 3);
    for (;;) Sleep(INFINITE);
}
bool present_hung() {
    const std::int64_t since = g_present_entered.load(std::memory_order_relaxed);
    if (!since || g_app.in_process) return false;
    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now); QueryPerformanceFrequency(&f);
    return now.QuadPart - since > 2 * f.QuadPart;  // (2 s: a Present at 120 Hz takes under 10 ms; a mode change well under that)
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_INPUT: {
            RAWINPUT raw{};
            UINT size = sizeof(raw);
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) != UINT(-1) &&
                raw.header.dwType == RIM_TYPEMOUSE && !(raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) &&
                (raw.data.mouse.lLastX || raw.data.mouse.lLastY) && !g_bench_input_owned.load(std::memory_order_relaxed))
                take_mouse(qpc_now(), raw.data.mouse.lLastX, raw.data.mouse.lLastY);
            break;  // DefWindowProc must still run for WM_INPUT cleanup
        }
        case WM_TIMER:
            if (present_hung()) give_up("a refresh has been inside the swap chain's Present for over 2 s");
            if (!g_app.running || (g_app.game_process && WaitForSingleObject(g_app.game_process, 0) == WAIT_OBJECT_0) ||
                g_app.shared->magic != kMagic) {
                g_app.running = false;
                DestroyWindow(hwnd);
                return 0;
            }
            follow_game_window();
            return 0;
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_NCHITTEST: return HTTRANSPARENT;
        case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// The in-process presenter's side of the mouse ring: creates it, starts the helper and feeds its events in, on a thread
// of its own (the render thread never waits for the mouse).
std::thread start_mouse_from_helper() {
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(MouseRing), mouse_ring_name(g_app.pid).c_str());
    auto* ring = map ? static_cast<MouseRing*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(MouseRing))) : nullptr;
    HANDLE signal = CreateEventW(nullptr, FALSE, FALSE, mouse_event_name(g_app.pid).c_str());
    std::wstring cmd = L"\"" + (g_app.base_dir / L"FrameWarpPresenter.exe").wstring() + L"\" --mouse-for " + std::to_wstring(g_app.pid);
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!ring || !signal || !CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        logf("in the game's process: the mouse helper did not start - no raw mouse input");
        return {};
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    logf("in the game's process: raw mouse input from a helper process (pid %lu)", pi.dwProcessId);
    return std::thread([ring, signal]() {
        LONG64 read = 0;
        while (g_app.running) {
            if (WaitForSingleObject(signal, 100) != WAIT_OBJECT_0) continue;
            const LONG64 written = InterlockedCompareExchange64(&ring->written, 0, 0);
            if (written - read > LONG64(MouseRing::kSize)) read = written - MouseRing::kSize;
            for (; read < written; ++read) {
                const MouseRing::Event e = ring->events[read % MouseRing::kSize];
                take_mouse(e.qpc, e.dx, e.dy);
            }
        }
    });
}

#ifndef FW_PRESENTER_DLL
MouseRing* g_mouse_ring = nullptr;
HANDLE g_mouse_signal = nullptr;

LRESULT CALLBACK mouse_helper_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INPUT) {
        RAWINPUT raw{};
        UINT size = sizeof(raw);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) != UINT(-1) &&
            raw.header.dwType == RIM_TYPEMOUSE && !(raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) &&
            (raw.data.mouse.lLastX || raw.data.mouse.lLastY))
        {
            const LONG64 n = g_mouse_ring->written;
            g_mouse_ring->events[n % MouseRing::kSize] = {qpc_now(), raw.data.mouse.lLastX, raw.data.mouse.lLastY};
            InterlockedExchange64(&g_mouse_ring->written, n + 1);
            SetEvent(g_mouse_signal);
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// FrameWarpPresenter.exe --mouse-for <pid>: the raw mouse for the presenter inside that game; ends with the game.
int mouse_helper(HINSTANCE instance, DWORD pid) {
    HANDLE game = OpenProcess(SYNCHRONIZE, FALSE, pid);
    HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mouse_ring_name(pid).c_str());
    g_mouse_signal = OpenEventW(EVENT_MODIFY_STATE, FALSE, mouse_event_name(pid).c_str());
    g_mouse_ring = map ? static_cast<MouseRing*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(MouseRing))) : nullptr;
    if (!game || !g_mouse_signal || !g_mouse_ring) return 1;
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    WNDCLASSW wc{};
    wc.lpfnWndProc = mouse_helper_proc; wc.hInstance = instance; wc.lpszClassName = L"FrameWarpMouse";
    RegisterClassW(&wc);
    HWND window = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"FrameWarp mouse", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
    RAWINPUTDEVICE rid{0x01, 0x02, RIDEV_INPUTSINK, window};  // generic desktop / mouse
    if (!window || !RegisterRawInputDevices(&rid, 1, sizeof(rid))) return 1;
    for (;;) {
        if (MsgWaitForMultipleObjects(1, &game, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0) return 0;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
    }
}
#endif

bool open_shared(DWORD pid) {
    for (int attempt = 0; attempt < 300; ++attempt) {
        g_app.mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, map_name(pid).c_str());
        if (g_app.mapping) break;
        Sleep(100);
    }
    if (!g_app.mapping) return false;
    g_app.shared = static_cast<Shared*>(MapViewOfFile(g_app.mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
    if (!g_app.shared || g_app.shared->magic != kMagic || g_app.shared->version != kVersion) return false;
    for (int attempt = 0; attempt < 600 && (!g_app.shared->game_hwnd || !g_app.shared->backbuffer_width); ++attempt) Sleep(100);
    if (g_app.shadow) {  // (see App::shadow)
        g_app.real_shared = g_app.shared;
        g_app.shared = new Shared;
        std::memcpy(g_app.shared, g_app.real_shared, sizeof(Shared));
    }
    return g_app.shared->game_hwnd && g_app.shared->backbuffer_width;
}

}  // namespace
}  // namespace fw

static int presenter_main(HINSTANCE instance, DWORD pid, const std::filesystem::path& base_dir, ID3D12Device* device) {
    using namespace fw;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_qpc_to_seconds = 1.0 / double(f.QuadPart); g_qpc_frequency = f.QuadPart;
    g_app.pid = pid;
    g_app.base_dir = base_dir;
    g_app.device = device;
    g_app.in_process = device != nullptr;
    g_app.ui_thread = GetCurrentThreadId();
    // Logs, calibration and captures go next to the presenter; some game folders only let administrators
    // write (the game then runs as the user), so fall back to the user's local app data.
    {
        wchar_t shadow[4]{};
        g_app.shadow = g_app.in_process && GetEnvironmentVariableW(L"FW_SHADOW_INTAKE", shadow, 4) && shadow[0] == L'1';
        if (g_app.shadow) g_app.base_dir /= L"shadow";  // (its own logs and shader cache: the exe keeps FrameWarp's)
        wchar_t game_intake[4]{};
        g_app.game_intake = g_app.in_process && !g_app.shadow && GetEnvironmentVariableW(L"FW_GAME_INTAKE", game_intake, 4) && game_intake[0] == L'1';
        if (g_app.game_intake) g_app.base_dir /= L"game_intake";  // (its own logs and shader cache, as the shadow's)
    }
    g_app.data_dir = g_app.base_dir;
    {
        // (the folder itself tested - the shader cache and the camera profiles need it; the logs folder is made only with
        // detailed diagnostics on, see set_diagnostics)
        std::error_code ec;
        const auto probe = g_app.base_dir / L".write-test";
        FILE* written = _wfsopen(probe.c_str(), L"w", _SH_DENYNO);
        if (written) { std::fclose(written); std::filesystem::remove(probe, ec); }
        else {
            wchar_t local[MAX_PATH]{};
            if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH))
                g_app.data_dir = std::filesystem::path(local) / L"FrameWarp" / g_app.base_dir.parent_path().filename();
            std::filesystem::create_directories(g_app.data_dir, ec);
        }
    }
    g_files.start();
    { wchar_t v[4]{}; if (GetEnvironmentVariableW(L"FW_DIAG", v, 4) && v[0] == L'1') set_diagnostics(true); }  // (see set_diagnostics)
    if (!g_app.pid) { logf("usage: FrameWarpPresenter --pid <game pid>"); return 1; }

    // One presenter per game.
    const std::wstring mutex_name = L"Local\\FrameWarpPresenter_" + std::to_wstring(g_app.pid);
    HANDLE single = g_app.shadow || g_app.game_intake ? nullptr : CreateMutexW(nullptr, TRUE, mutex_name.c_str());  // (the shadow beside the exe: see App::shadow)
    if (single && GetLastError() == ERROR_ALREADY_EXISTS) { logf("presenter already running"); g_files.stop(); return 0; }

    g_app.game_process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, g_app.pid);
    wchar_t game_exe[MAX_PATH]{}; DWORD len = MAX_PATH;
    if (g_app.game_process && QueryFullProcessImageNameW(g_app.game_process, 0, game_exe, &len))
        g_app.profile_path = g_app.data_dir / L"profiles" / (std::filesystem::path(game_exe).stem().wstring() + L".txt");
    else
        g_app.profile_path = g_app.data_dir / L"profiles" / L"default.txt";
    if (!open_shared(g_app.pid)) {
        logf("shared memory from the game add-on not found");
        if (single) CloseHandle(single);  // (inside the game: the presenter the add-on falls back to must not find it taken)
        g_files.stop();
        return 1;
    }
    g_app.shared->presenter.pid = static_cast<LONG>(GetCurrentProcessId());
    g_app.game = reinterpret_cast<HWND>(g_app.shared->game_hwnd);
    load_profile();
    logf("attached to pid %lu, backbuffer %ux%u fmt %u cs %u", g_app.pid, g_app.shared->backbuffer_width,
         g_app.shared->backbuffer_height, g_app.shared->backbuffer_format, g_app.shared->color_space);
    // (the add-on starts the presenter without Steam's variables, so the overlay should not take it for the game - see give_up)
    if (!g_app.in_process)
        logf("Steam overlay in the presenter's process: %s", GetModuleHandleW(L"gameoverlayrenderer64.dll") ? "YES (injected - see give_up)" : "no");

    // Render thread priority matters as much as GPU priority for hitting every vblank.
    if (!g_app.in_process) SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    apply_gpu_priority(g_app.shared->settings.gpu_priority);
    {
        const std::uint32_t hags = hardware_scheduling(g_app.shared->adapter);
        g_app.shared->presenter.hardware_scheduling = hags;
        logf("hardware-accelerated GPU scheduling: %s", hags == 2 ? "on" : hags == 1 ? "OFF (output may not reach the refresh rate)" : "unknown");
    }

    // Real pixels everywhere. Without this, on a display with Windows scaling (laptops: 125-150%) the game
    // window's size reads scaled (2560x1440 for a 4K panel at 150%) and the overlay showed only the
    // top-left part of the frame, enlarged.
    if (g_app.in_process) SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);  // (the game's own: this thread only)
    else SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW wc{};
    wc.lpfnWndProc = window_proc; wc.hInstance = instance; wc.lpszClassName = L"FrameWarpOverlay";
    wc.hCursor = nullptr;
    RegisterClassW(&wc);
    // Click-through, never activated, no redirection surface (content comes from DirectComposition).
    g_app.overlay = CreateWindowExW(WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW |
                                        WS_EX_NOREDIRECTIONBITMAP,
                                    wc.lpszClassName, L"FrameWarp", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, instance, nullptr);
    SetLayeredWindowAttributes(g_app.overlay, 0, 255, LWA_ALPHA);
    // (not inside the game: raw input is one registration per process and usage - ours would take the game's mouse; there
    // a helper process reads it - see MouseRing)
    RAWINPUTDEVICE rid{0x01, 0x02, RIDEV_INPUTSINK, g_app.overlay};  // generic desktop / mouse
    std::thread mouse_reader;
    if (g_app.shadow) logf("shadow intake (development): Show original's intake beside FrameWarpPresenter.exe - no window, no claims");
    else if (g_app.game_intake) logf("the intake in the game: frames taken in on the game's own queue, handed to FrameWarpPresenter.exe - no window");
    else if (g_app.in_process) mouse_reader = start_mouse_from_helper();
    else if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) logf("raw input registration failed");
    SetTimer(g_app.overlay, 1, 100, nullptr);
    follow_game_window();
    std::thread bench_input;
    {   // (TestBench - as render_thread reads it; g_bench.on is set there, not started yet)
        wchar_t v[4]{};
        if (GetEnvironmentVariableW(L"FW_TESTBENCH", v, 4) && v[0] == L'1') bench_input = std::thread(bench_input_thread);
    }

    std::thread renderer(render_thread);
    SetThreadPriority(renderer.native_handle(), THREAD_PRIORITY_TIME_CRITICAL);
    std::thread controller(controller_thread);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    g_app.running = false;
    // (a render thread blocked for good - see give_up - would keep the process alive after the game has gone)
    if (!g_app.in_process && WaitForSingleObject(renderer.native_handle(), 5000) == WAIT_TIMEOUT)
        give_up("the render thread did not end within 5 s of the presenter stopping");
    renderer.join();
    controller.join();
    if (mouse_reader.joinable()) mouse_reader.join();
    if (bench_input.joinable()) bench_input.join();
    if (g_app.shared) g_app.shared->presenter.pid = 0;
    logf("exit");
    g_files.stop();
    for (FILE* csv : {g_app.csv_events, g_app.csv_mouse, g_app.csv_sources, g_app.csv_outputs, g_app.csv_motion, g_app.csv_stick, g_app.csv_hooks, g_app.csv_upscaler, g_app.csv_share, g_app.csv_probe}) if (csv) std::fclose(csv);
    if (g_app.log) std::fclose(g_app.log);
    if (single) CloseHandle(single);
    return g_app.start_failed ? 2 : 0;
}

#ifdef FW_PRESENTER_DLL
// The presenter inside the game: FrameWarpPresenter.dll, called by the add-on on a thread of its own with the game's
// D3D12 device; returns when the presenter ends (not 0: it did not start - see App::start_failed).
// (the intake in the game: the queue the game presents on, from the add-on at each present - see App::game_intake)
extern "C" __declspec(dllexport) void fw_presenter_game_queue(ID3D12CommandQueue* queue) {
    fw::g_app.game_queue.store(queue);
    fw::g_app.last_present_qpc.store(fw::qpc_now());
    std::lock_guard<std::mutex> lock(fw::g_app.present_mutex);
    if (fw::g_app.present_renderer && fw::g_app.present_renderer->intake_at_present()) fw::g_app.present_renderer->flush_at_present();
}
// (development - dev/handoff_e2e: the intake in the game held and let go, as if its thread stopped)
extern "C" __declspec(dllexport) void fw_presenter_game_pause(int on) { fw::g_app.game_pause.store(on != 0); }

extern "C" __declspec(dllexport) int fw_presenter_run(DWORD pid, ID3D12Device* device, const wchar_t* base_dir) {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&fw_presenter_run), &self);
    return presenter_main(self, pid, base_dir, device);
}
#else
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    DWORD pid = 0;
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::wstring(argv[i]) == L"--pid") pid = static_cast<DWORD>(std::wcstoul(argv[i + 1], nullptr, 10));
        if (std::wstring(argv[i]) == L"--mouse-for") return fw::mouse_helper(instance, static_cast<DWORD>(std::wcstoul(argv[i + 1], nullptr, 10)));
        // (--env NAME=VALUE: the add-on's switches - development keys, FW_DIAG - when it starts the presenter through Explorer,
        // whose environment is not the game's: see the add-on's launch_presenter)
        if (std::wstring(argv[i]) == L"--env") {
            const std::wstring kv = argv[i + 1];
            const auto eq = kv.find(L'=');
            if (eq != std::wstring::npos && eq > 0) SetEnvironmentVariableW(kv.substr(0, eq).c_str(), kv.substr(eq + 1).c_str());
        }
    }
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return presenter_main(instance, pid, std::filesystem::path(exe).parent_path(), nullptr);
}
#endif
