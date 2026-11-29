#pragma once
// Presenter-side D3D12: own device + high-priority queue on the game's adapter, a DirectComposition
// swapchain on the overlay window, conversion of shared captures into typed private textures, and
// the final blit. Latewarp evaluation is recorded between ingest() and present().
#include "presenter/hud_learn_rules.hpp"
#include "presenter/latewarp12.hpp"
#include "shared/protocol.hpp"
#include <d3d12.h>
#include <dcomp.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <functional>
#include <vector>
#include <unordered_map>
#include <mutex>
#include <atomic>
#include <cstdio>
#include <memory>

namespace fw {
using Microsoft::WRL::ComPtr;
class OutputEffects;

// The warp passes' second block of root constants (cbuffer W): wmat 16, wproj 4, the claims homography 10.
constexpr unsigned kWConstants = 30;

struct IngestedSource {
    bool valid = false;
    bool has_hudless = false, has_ui = false, has_depth = false, has_scene = false;
    bool ui_from_hudless = false;  // (the UI layer taken from the frame and the HUD-less picture - see cs_hudless_ui)
    bool scene_derived = false;    // (the scenery under a colour UI layer taken out of the frame, in kPHudless - see cs_layer_unblend)
    std::uint32_t color_w = 0, color_h = 0;
    Rect2 color_rect, depth_rect;
    bool has_motion = false;  // game motion vectors converted into the private motion texture
    bool motion_estimated = false;  // ...or none from the game: XPAR's own, estimated from the picture
    std::uint32_t motion_candidate = 0;  // the motion search: the candidate in kPMotionProbe (0: none)
    // Frame generation (the game's own): images generated between the previous frame and this one, taken in
    // with it (kPGen0..), of per_frame per frame; taken image i is the game's number gen_index[i], showing the
    // moment gen_index[i] / (per_frame + 1) of the way from the previous frame.
    int generated = 0, per_frame = 0;
    int gen_index[kMaxGenerated] = {};
    // HUD learning (the add-on's hud_learn): where the final picture differs from a copy taken at a candidate point.
    bool has_probe = false;
    std::uint32_t hud_candidate = 0;
    bool has_stencil = false;  // the game's stencil on the depth's grid, in kPStencil (StencilMask=1, development - see stencil_character)
    std::uint32_t hud_learned = 0;  // the UI coverage is the learned point's (1), or empty: it did not draw (2)
};

// A recorded frame (Renderer::record_frame), tight rows: the picture shrunk to about 1080 lines (R11G11B10_FLOAT), depth
// (R32_FLOAT) and motion vectors (R16G16_FLOAT) at render resolution, the HUD layer's coverage (R8, the picture's size; empty
// without one).
struct RecordedFrame {
    std::uint64_t tag = 0;
    std::uint32_t cw = 0, ch = 0, dw = 0, dh = 0;
    std::vector<std::uint8_t> colour, depth, motion, ui;
    std::vector<std::uint8_t> stencil;  // (StencilMask=1: the game's stencil on the depth's grid, R8 - empty without; stencil_<i>.bin)
    bool output = false;  // (record_output: what the warp showed for game frame `tag` - colour alone, the picture's recorded size)
    int gen = -1;         // (record_generated: the frame's generated image of this index - colour alone, as output)
    bool source = false;  // (record_output with a crop and source: the picture the warp read, not what it showed)
};

// HUD detection frames: learned from, skipped for too few telling pixels, or held back by the
// whole-frame guard (too many pixels looked like HUD).
struct HudStats {
    int frames = 0, learned = 0, too_little = 0, guarded = 0;
    double evidence_sum = 0, changed_sum = 0;  // the telling pixels that looked unchanged / changed, summed over frames
    double share_sum = 0;  // HUD-like share of the telling pixels, over learned frames
    int scene_frames = 0;  // frames whose HUD came from the upscaler's output instead
    double scene_share_sum = 0;  // share of the screen found to be HUD, summed over those frames
    double scene_pass_ms[18] = {};  // GPU time per pass, summed (the last one is the full-resolution final pass)
};

// Least-squares sums relating the game's motion vectors g to the camera-only motion c (uv per frame,
// towards the previous frame) over one game frame; the scale that maps g to uv is sum(g*c) / sum(g*g).
struct MotionFit {
    double gc[2] = {}, gg[2] = {}, cc[2] = {};
    double samples = 0, moving = 0;  // pixels used / pixels flagged as moving objects
    std::uint64_t frame = 0;         // the game frame the sums are from
};

class Renderer {
public:
    ~Renderer();
    // (2.2 Phase 0, development: the presenter inside the game - the renderer on the game's own device instead of one of
    // its own; set before init)
    void use_device(ID3D12Device* device) { external_device_ = device; }
    bool init(const LUID& adapter, HWND window, std::uint32_t width, std::uint32_t height, DXGI_FORMAT game_format,
              std::uint32_t color_space, std::string& error);
    ID3D12Device* device() const { return device_.Get(); }
    HANDLE waitable() const { return waitable_; }
    const char* queue_priority() const { return priority_name_; }
    // Shaders kept on disk (set before init; empty: none - compiled every time): the compiled code of each, valid for the
    // same shader source - a shader built into the presenter (bake_shaders) is taken first. What init did with them, for the
    // log.
    static void set_shader_cache(const std::wstring& dir);
    // Every shader compiled into one file, the presenter's built-in pack (src/presenter/shader_bake.cpp, at build time).
    // False: one failed to compile or the file could not be written.
    static bool bake_shaders(const std::wstring& file, std::string& report);
    const std::string& shader_report() const { return shader_report_; }
    bool resize(std::uint32_t width, std::uint32_t height);
    // The game's picture format and colour space (HDR on/off): swap chain format, final pass and colour space follow.
    bool set_output(DXGI_FORMAT game_format, std::uint32_t color_space);
    std::uint32_t color_space() const { return color_space_; }
    // 1: a frame can only start once the previous one is displayed; 2: one frame may wait in the queue.
    void set_frame_latency(UINT frames) { if (frames != frame_latency_) { swapchain_->SetMaximumFrameLatency(frames); frame_latency_ = frames; } }
    std::uint32_t width() const { return width_; }
    std::uint32_t height() const { return height_; }

    // Shared objects of one producer session.
    bool open_session(DWORD pid, std::uint64_t session, std::string& error);
    bool session_open(std::uint64_t session) const { return fence_game_ && session_ == session; }
    // Last game fence value the GPU has finished: only frames at or below it are taken, so the
    // presenter never queues behind the game's in-flight GPU work.
    std::uint64_t game_fence_completed() const { return fence_game_ ? fence_game_->GetCompletedValue() : 0; }

    // Frame recording. begin_frame starts a refresh (warp + present) on the realtime queue.
    ID3D12GraphicsCommandList* begin_frame();
    // Split queues (XPAR's own engine, paced): a new game frame is taken in on its own compute queue
    // (normal priority) into one set of the textures the warp reads, while the warp keeps reading the
    // other, shown set; the warp never waits behind the several ms of HUD/mask work of a new frame.
    // Without split queues everything is recorded on the realtime queue as before.
    // set_split switches the mode (waits for the GPU; call with no frame being taken in): true if changed.
    bool set_split(bool on);
    bool split() const { return split_; }
    // The intake between the warps (split queues): each piece of a game frame's intake starts on the GPU only after a chosen
    // refresh's warp, packed by its measured GPU time into the gaps between the warps - run together, the intake's compute queue
    // and the refresh queue share the GPU, the warp 2.1-2.5x slower (dev/seq_replay FW_WARP_BENCH=2, Metro 2033 Redux, 2026-11-07).
    // set_intake_window: the next refresh's warp submission (QPC) and the refresh period. intake_break: the piece recorded so far
    // submitted, the next one begun (piece: 0 the intake's start, 1 its analysis, 2 HUD/mask/memory). The game never waits for it.
    void set_intake_gate(bool on) { gate_on_ = on; }
    // GPU timestamps and counts read back for the log alone - the passes' times (pass_stamp, take_pass_times) and the HUD
    // detection's (take_hud_stats): the presenter keeps them on only while diagnostics are recorded; on by default (dev/seq_replay)
    void set_log_stamps(bool on) { log_stamps_ = on; }
    bool intake_gate() const { return gate_on_; }
    void set_intake_window(std::int64_t next_tick_qpc, std::int64_t period_qpc) { gate_tick_ = next_tick_qpc; gate_period_ = period_qpc; }
    void set_intake_piece(int piece) { gate_piece_ = std::clamp(piece, 0, 3); }
    void intake_break(int next_piece);
    std::string intake_gate_report();
    // Starts recording the taking in of a game frame (the intake queue when split, else as begin_frame);
    // submit_work submits it. mark_intake_complete: the frame's work is all submitted - show_intake then
    // makes it the shown set once the GPU has finished it (true when it did: switch the source then).
    ID3D12GraphicsCommandList* begin_intake();
    void mark_intake_complete() { if (split_) pending_show_ = fence_values_[1]; }
    bool intake_pending() const { return split_ && pending_show_ != 0; }
    bool show_intake();
    // Fence values of the intake work (the realtime queue's fence without split queues).
    std::uint64_t intake_submitted() const { return fence_values_[split_ ? 1 : 0]; }
    bool intake_completed(std::uint64_t value) const { return fences_[split_ ? 1 : 0]->GetCompletedValue() >= value; }
    void wait_for_intake(std::uint64_t value);
    // Development (FW_D3D_DEBUG=1): prints the debug layer's errors since the last call; returns their number.
    int print_debug_messages();
    // Records conversion of slot `slot` into private textures; the queue waits for the game's fence.
    // after_depth (optional) runs once depth and motion vectors are recorded, before the colour work.
    IngestedSource ingest(const Shared& shared, int slot, const std::function<void(const IngestedSource&)>& after_depth = {});
    // Latewarp inputs referring to the private textures of the last ingest.
    LatewarpInputs latewarp_inputs(const IngestedSource& src, bool use_ui_tags, bool for_latewarp = true);
    // Blits the warped output (or the unwarped private backbuffer) to the swapchain and presents.
    // marker: 0 none, 1 green (warped), 2 red (original).
    // newest: the swapchain shows the newest finished frame at each refresh and drops one still waiting (paced:
    // the presenter itself presents once per refresh; a frame that misses its refresh is replaced by the next
    // one instead of holding every frame after it a refresh back). Otherwise each frame waits for a refresh.
    void finish_frame(bool warped, int marker, bool newest = false);
    // The frame counter drawn by the final pass (Settings::fps_counter: 0 off, 1-4 the corner) with the game's frames and the
    // refreshes a second (at most 999 each), scale times its size (1-4); dirty: what it shows changed since the last picture
    // presented - one is presented for it even when the picture is the same (main.cpp, as_is).
    void set_fps_counter(std::uint32_t corner, std::uint32_t game, std::uint32_t out, std::uint32_t scale = 1) {
        fps_word_ = corner ? (std::min(corner, 4u) << 4) | (std::min(game, 999u) << 9) | (std::min(out, 999u) << 19) : 0u;
        fps_extra_ = (fps_extra_ & ~3u) | (std::clamp(scale, 1u, 4u) - 1u);
    }
    // The latency rows under it (Settings::latency_counter): FT, the game's frame time, and XPAR, what the warp adds or takes
    // off against the game's own latency (ms, rounded; each shown blank while not known).
    void set_latency_rows(bool on, bool ft_known, float ft_ms, bool xpar_known, float xpar_ms) {
        std::uint32_t e = fps_extra_ & 3u;
        if (on) {
            e |= 4u;
            const auto ms = [](float v) { return std::min(999u, static_cast<std::uint32_t>(std::fabs(v) + 0.5f)); };
            if (ft_known) e |= (1u << 25) | (ms(ft_ms) << 4);
            if (xpar_known) e |= 8u | (ms(xpar_ms) << 14) | (xpar_ms < 0.0f && ms(xpar_ms) ? 1u << 24 : 0u);
        }
        fps_extra_ = e;
    }
    // The "WITH FG:" row under GAME, while the game's frame generation runs (on): the frames a second with it, its generated
    // images included (known false: blank).
    void set_generated_row(bool on, bool known, float per_second) {
        fps_extra2_ = on ? 1u | (known ? 2u | (std::min(999u, static_cast<std::uint32_t>(per_second + 0.5f)) << 2) : 0u) : 0u;
    }
    bool fps_counter_dirty() const {
        return fps_word_ != fps_word_drawn_ || (fps_word_ && (fps_extra_ != fps_extra_drawn_ || fps_extra2_ != fps_extra2_drawn_));
    }
    // The game's ReShade effects on the presented pictures (output_effects.hpp; Settings::reshade_on_output): attached to the swap chain
    // here (false: it could not start - fx->note() says why), driven around the final pass, made again when the swap chain's buffers or
    // colour space change. Set after init; outlives the renderer or is set back to null before it goes.
    bool set_output_effects(OutputEffects* fx);
    // Nothing new to show this refresh (the picture presented last is still the right one): what the refresh
    // recorded so far (a frame taken in on the same queue, for one) is submitted, with no warp, no blit and no
    // present - the composition keeps showing the last picture.
    // may_quiet: the caller knows the refresh recorded nothing of its own (XPAR's own engine, the picture shown as it is) - with
    // set_quiet_skips on, the list is then dropped instead of submitted (see skip_frame).
    void skip_frame(bool may_quiet = false);
    // Fewer interruptions of the game (Feature test, 2026-11-21): refreshes with nothing new send nothing to the GPU, and a game
    // frame's analysis and HUD/mask/memory go as one intake piece instead of two. Each submission, even an empty one, stops the
    // game's GPU work for a moment (AC6, ReShade menu open: ~270 a second, the GPU ~10% idle between the two processes).
    void set_quiet_skips(bool on) { quiet_skips_ = on; }
    void set_one_piece(bool on) { one_piece_ = on; }
    std::uint32_t take_quiet_skips() { const auto n = quiet_skipped_; quiet_skipped_ = 0; return n; }
    // Submits the work recorded since begin_frame without presenting (a new game frame taken in between
    // refreshes, so the refresh itself only warps).
    // continuation: the second half of a frame taken in over two submissions (for the GPU usage log).
    void submit_work(bool continuation = false);
    float last_intake_gpu_ms() const { return intake_gpu_ms_; }  // GPU span of the last such submission
    // GPU time spent by the presenter since the last call, for the log: new game frames taken in (split
    // into depth/motion incl. the camera-estimation readback, 4K colour copies, and the rest: HUD
    // detection, masks, motion analysis) and warped refreshes.
    struct GpuUsage {
        std::uint32_t intakes = 0, warps = 0, split = 0, skipped = 0;
        double intake_ms = 0, access_ms = 0, depth_ms = 0, colour_ms = 0, rest_ms = 0, warp_ms = 0;
    };
    GpuUsage take_gpu_usage() { const GpuUsage u = usage_; usage_ = {}; return u; }
    // Submissions to the GPU since the last call: [0] the refresh queue's, [1] the intake queue's (split queues). At the
    // realtime scheduling priority each one interrupts the game's work.
    std::array<std::uint32_t, 2> take_submissions() { const auto s = submissions_; submissions_ = {}; return s; }
    // The work on each game frame after its textures are taken in, pass by pass (GPU timestamps): pass_stamp(p)
    // marks the end of pass p (kPassStart its beginning); each pass's time is from the stamp before it.
    // The warp of each refresh likewise (own_warp): kPassWarpStart its beginning, then moving objects' splat, the claims
    // (forward splat), the lean 2x2 pass, the rest (or the full warp) and the moving objects' fix.
    // (kPassIngest: the intake itself - stamped by the replay only, dev/seq_replay FW_TIMES)
    enum IntakePass { kPassStart, kPassIngest, kPassAnalyze, kPassObjects, kPassHud, kPassCharacter, kPassMask, kPassMemory,
                      kPassWarpStart, kPassWarpObjects, kPassWarpClaim, kPassWarpLean, kPassWarpRest, kPassWarpFix,
                      // (XPAR's own motion estimate by part - stamped only with set_flow_stamps, dev/warp_replay FW_FLOW_TIMES)
                      kPassFlowStart, kPassFlowPyramid, kPassFlowSolve, kPassFlowFill, kPassFlowOut,
                      // (the motion analysis and the follow share apart - stamped only with set_share_stamps, dev/seq_replay FW_TIMES:
                      // kPassAnalyzeOnly ends analyze_motion, kPassShareOnly the share before its own-motion part, then kPassAnalyze)
                      kPassAnalyzeOnly, kPassShareOnly,
                      // (the start of an intake piece after intake_break: a gap, not counted - as kPassWarpStart)
                      kPassPiece, kPassKinds };
    struct PassTimes { double ms[kPassKinds] = {}; std::uint32_t frames = 0, warps = 0; };
    void pass_stamp(IntakePass pass);
    PassTimes take_pass_times() { const PassTimes t = pass_times_; pass_times_ = {}; return t; }
    // Debug: tints the no-warp mask and the HUD score onto the warped output (call after Latewarp).
    void tint_mask();
    // FrameWarp's own warp engine (experimental): writes the warped output like Latewarp would.
    // source_to_target maps the rendered frame's clip space (with depth) to the displayed camera's (row vectors).
    // memory: what the warp uncovers beside held pixels and at the frame's edges comes from the background
    // memory when it holds that spot (see update_memory).
    // generated: show the game's generated image of that index (frame generation, see prepare_generated)
    // instead of the frame; source_to_target is then that image's camera's.
    bool own_warp(const IngestedSource& src, bool use_ui_tags, bool use_mask, const float source_to_target[16], bool depth_inverted,
                  bool memory = false, int generated = -1, bool soft_edge = false, const float* input_to_target = nullptr);
    // Frame generation, once per game frame (after the motion analysis): the generated images taken in with
    // the frame made ready for the warp - each one's depth (this frame's, moved back along the motion vectors
    // to the image's moment) and, with the HUD-less picture and UI layer, the UI they show taken back out
    // (the warp puts the frame's UI back over it, as on every frame).
    void prepare_generated(const IngestedSource& src, float scale_x, float scale_y, bool scale_valid, bool use_ui_tags, bool depth_inverted);
    // ...and once frame generation is off: whether its textures are still held, and letting them go (both
    // texture sets and the game's shared copies; waits for the GPU).
    bool has_generated() const;
    void release_generated();
    // Video memory short (the presenter's memory guard, main.cpp): the sight reticle layers and the background memory let
    // go of - made again when they are used again (the layers once a sight's window is seen again). Safe at any time: the
    // warp reads neither once its textures are gone, and the GPU is done with them before they are freed (retire).
    void release_reticle_layers();
    void release_memory();
    // Background memory (once per game frame, after the no-warp mask): the scenery around the view as last
    // seen, behind held pixels and just beyond the frame, carried along with the camera (clip_to_prev_clip
    // of this frame) and forgotten after about a second. consecutive: the previous frame taken in was the
    // game's previous frame (otherwise the memory starts over). False: none for this frame.
    bool update_memory(const IngestedSource& src, const float clip_to_prev_clip[16], bool depth_inverted, bool consecutive);
    // Signalled value that completes all realtime-queue work recorded so far.
    std::uint64_t submitted_value() const { return fence_values_[0]; }
    bool completed(std::uint64_t value) const { return fences_[0]->GetCompletedValue() >= value; }
    HRESULT device_removed_reason() const { return device_ ? device_->GetDeviceRemovedReason() : S_OK; }
    // Notes about shared buffers opened during ingest (size/format changes), drained for logging.
    std::vector<std::string> take_notes() { std::vector<std::string> n; n.swap(notes_); return n; }
    bool wait_idle();  // false: a queue's work had not completed when the wait ran out (2 s)
    // How often a command allocator was still in use by the GPU when it was to be reset (a wait that ran out): replaced by a new one.
    std::uint64_t allocators_replaced() const { return allocators_replaced_; }
    // Descriptor table copies: most one command list used, and how often a list needed more than a bank holds (wrapped around).
    unsigned bank_peak() const { return bank_peak_; }
    std::uint64_t bank_overflows() const { return bank_overflows_; }
    std::uint64_t intakes_unallocated() const { return intakes_unallocated_; }
    void wait_for(std::uint64_t value);
    void flush_and_wait();  // submit what is recorded, wait for it, continue recording the same frame  // until the GPU completed `value` (see submitted_value)
    float last_gpu_ms() const { return gpu_ms_; }
    // Timing of the most recently completed presenter frame, all in CPU QPC ticks.
    struct FrameTiming { std::int64_t submit = 0, gpu_start = 0, gpu_end = 0; bool valid = false; };
    FrameTiming last_timing() const { return timing_; }
    // DXGI frame statistics after the latest present (0 when unavailable).
    struct PresentStats { UINT last_present_count = 0, present_count = 0, present_refresh = 0, sync_refresh = 0; std::int64_t sync_qpc = 0; HRESULT hr = S_OK; };
    PresentStats present_stats() const { return present_stats_; }
    // Once per new game frame with depth and motion vectors: per-pixel object motion (scaled game motion
    // vectors minus the camera-only motion from depth + clipToPrevClip), for the masks, plus the
    // motion-vector scale fit of `frame` (read back a few frames later, see take_motion_fit).
    // near_rule: pixels near the camera that move against the camera model count as attached; turn_rule:
    // so do pixels nearly still on screen while the camera turns (third-person orbit cameras). See cs_analyze.
    // The game's vectors drawn only on what moves on its own (ingest's partial motion): the rest, the scenery, from depth and the camera found
    // (clip_to_prev_clip of the game's own camera, followed this frame) instead of XPAR's estimate. scale: the analysis' (raw -> uv).
    void fill_from_camera(const float clip_to_prev_clip[16], float scale_x, float scale_y);
    void analyze_motion(const IngestedSource& src, const float clip_to_prev_clip[16], float scale_x, float scale_y, bool scale_valid,
                        bool depth_inverted = true, bool near_rule = true, bool turn_rule = false, std::uint64_t frame = 0,
                        float floor_pivot_depth = 0.0f);
    // StencilMask=1 (development, plan_character_coordinates.md option 2): the player's character from the game's depth-stencil, after
    // analyze_motion. The stencil values that mark characters are learned from the analysis (the share of each value's pixels it finds
    // attached to the camera); their pixels outline the characters, and the player's is the one the analysis finds attached while the camera
    // turns - or, still, last frame's (moved along the motion vectors). Its pixels are attached; the analysis' attached pixels beside it,
    // unmarked, are not. scale: the analysis' (raw -> uv). character_source(): 1 while the stencil gives the character (the panel says it).
    void stencil_character(const IngestedSource& src, const float view_to_clip[16], const float clip_to_prev[16], float scale_x, float scale_y,
                           bool scale_valid, bool depth_inverted = true);
    std::uint32_t character_source() const { return sten_found_ ? 1u : 0u; }
    std::string stencil_report() const {  // (development: the values taken, turning, found)
        std::string t = "values";
        for (int v = 0; v < 256; ++v) if ((sten_set_[v >> 5] >> (v & 31)) & 1u) t += " " + std::to_string(v);
        return t + (sten_turning_ ? ", turning" : ", still") + (sten_found_ ? ", found" : ", not found");
    }
    // The XPAR warp by forward splat (cs_warp_claim) instead of the search alone.
    void set_warp_splat(bool on) { warp_splat_ = on; }
    // The motion analysis holds what stays on screen only where the camera rig carries it (see cs_analyze, flag 2048):
    // not objects the player follows by turning.
    void set_rig_check(bool on) { rig_check_ = on; }
    // Forward splat in two passes (cs_own_warp_lean / _rest; default on): off runs the full warp on every pixel (A/B).
    void set_warp_blocks(bool on) { warp_blocks_ = on; }
    void set_warp_paths(bool on) { warp_paths_ = on; }
    // Captures (development): while on, every warp also runs once with the way it found each pixel (as set_warp_paths) into
    // a texture of its own - read_back(39) - so a capture saves the path map of the very refresh it saves the output of.
    void set_paths_capture(bool on) { paths_capture_ = on; }
    // Characters carried on along their own motion (see cs_share_resid / ow_own): game frames past the shown frame the warp
    // shows (0: not carried on)
    void set_warp_ahead(float frames) { warp_ahead_ = frames; }
    void set_own_smooth(int cells) { own_smooth_ = cells; }  // (the own motion spread over each character: taps this many cells apart; 0 not - 3 by default)
    void set_chars_carried(bool on) { chars_carried_ = on; }  // (characters carried as one by the turn - see cs_share_final)
    // (what the analysis finds attached and the share measures under the scenery's follows none of the turn - see cs_share_up)
    void set_attached_carried(bool on) { attached_carried_ = on; }
    // (the share's spread: 0 as before - kept apart by kind; 1 by distance alone; 2 also not across a depth step; 3 as 2,
    // twice as far)
    void set_share_spread(int mode) { share_spread_ = mode; }
    // (the shares the warp applies blended across seams within a surface - see cs_share_seam)
    void set_share_seam(bool on) { share_seam_ = on; }
    // A HUD layer taken from the frame and the HUD-less picture for a game that sends no layer (see cs_hudless_ui) - with the
    // option that splits them ("Keep HUD still"), else the HUD where the two differ, held, as before.
    void set_ui_from_hudless(bool on) { ui_from_hudless_ = on; }
    void set_colour_unblend(bool on) { colour_unblend_ = on; }
    void set_unblend_exact(bool on) { unblend_exact_ = on; }  // (dev: the scenery under a colour layer kept unclamped - see cs_layer_unblend)  // (dev: a colour UI layer as a coverage alone - see cs_layer_unblend)
    bool blend_linear() const { return blend_linear_; }
    bool layer_linear() const { return layer_linear_; }
    bool layer_fits() const { return layer_fits_; }
    void set_mem_resolution(unsigned level) { mem_res_ = level > 2 ? 2 : level; }  // (the memory at the picture's resolution, half, a quarter)
    void set_mem_vis_off(bool on) { mem_vis_off_ = on; }
    void set_mem_pos(bool on) { mem_pos_ = on; }  // (dev: memory content carried with its own position, not sampled - see mem_off)
    void set_mem_nearest(bool on) { mem_nearest_ = on; }  // (dev: the memory's colour carried from the nearest pixel, as before)  // (dev: the memory's checks for each of its pixels, no cs_mem_vis)
    void set_mem_fringe(bool on) { mem_fringe_ = on; }  // (the memory takes nothing beside what is clearly nearer - see mem_beside_nearer)
    void set_mem_age_old(bool on) { mem_age_old_ = on; }
    void set_mem_front(bool on) { mem_front_ = on; }
    void set_mem_static(bool on) { mem_static_ = on; }
    void set_mem_two(bool on) { mem_two_ = on; }
    // The memory's second layer as the frame before: only what that frame saw, carried to this one's camera - what is shown
    // between the two was seen by one of them, real pixels for the gaps movement opens (see update_memory). 0 off, 1 all of
    // its scenery, right up to what is held; 2 not beside what is held; 3 nor beside something nearer (the memory's rules).
    void set_mem_last(int mode) { mem_last_frame_ = mode; }
    void set_hud_keep_check(bool on) { hud_keep_check_ = on; }
    // Development: the attached rule (set_attached_carried) with XPAR's own motion estimate too - off: only with the game's vectors.
    void set_attached_estimated(bool on) { attached_est_ = on; }  // (dev: the HUD-less layer's kept coverage only while it still gives the frame - see cs_hudless_ui)  // (dev: the background memory in two layers - see ow_mem_front)  // (dev: held but still in the world remembered - see mem_static_held)  // (dev: what is visible always replaces the memory - see cs_memory's flag 8192)  // (dev: the memory older by a frame each frame, as before 2026-10-20)
    // (the share measured against the camera's whole motion - see share_measure_at, flag 256)
    void set_share_whole(bool on) { share_whole_ = on; }
    void set_infill_est(bool on) { infill_est_ = on; }
    void set_layer_faint_est(int k) { layer_faint_est_ = k; }  // (dev: faint panels seen through with the estimate - 0 never, 1 when it left the HUD out, 2 always)  // (dev: the memory fill with the motion estimate too)
    void set_flow_ui_off(bool on) { flow_ui_off_ = on; }  // (dev: the motion estimate not leaving the HUD layer out - see fl_under_hud)
    void set_att_smooth(bool on) { att_smooth_ = on; }  // (the attached rule by a running average of the frames - see cs_att_hist)
    // (the attached rule's cut: 0 - 0.75 of the band's share, 1 - 0.5, 2 - 0.3, default: what measures under it is held as
    // attached. 0.75 held RE Requiem's Leon lagging a turn's start - his edges flickered, seq_1 +10% over e89f586; 0.3 +3%,
    // the synthetic gun and characters' gains kept; the synthetic orbit_start's lagging character worse, +10..+78%)
    void set_att_cut(int k) { att_cut_ = k; }
    void set_share_full_mask(bool on) { share_full_mask_ = on; }  // (dev: the warp mask at output resolution with the share, as 2.0.0)
    void set_ring_old(bool on) { ring_old_ = on; }  // (dev: ow_ring without the scenery-behind rule, as before 2026-10-20)
    void set_fill_inside_old(bool on) { fill_inside_old_ = on; }  // (dev: the memory fill with no depth test - see ow_mem_fill)
    void set_memory_scenery(bool on) { memory_scenery_ = on; }  // (only scenery by the motion analysis into the memory - see cs_memory)
    void set_splat_turns(bool on) { splat_turns_ = on; }  // (the forward splat on pure turns too, with the follow share)
    void set_own_carried_only(bool on) { own_carried_only_ = on; }  // (own motion only where the share carries)
    void set_outline_scenery(bool on) { outline_scenery_ = on; }  // (outlines held only on what the share counts as scenery)
    void set_infill_memory(bool on) { infill_memory_ = on; }  // (uncovered areas: the background memory first)
    void set_infill_wide(bool on) { infill_wide_ = on; }
    // What a turn uncovers past the frame's edge, where the background memory has nothing: dithered - the frame as it is
    // there, and a dithered band inside the edge (the "Uncovered screen edges" setting, 2) - instead of soft/extended.
    void set_edge_dither(bool on) { edge_dither_ = on; }
    // The warp's picture from the nearest of the game's pixels, never a blend of neighbours (the "Whole pixels" setting - see ow_pick).
    void set_whole_pixels(bool on) { whole_pixels_ = on; }
    // Development (seq_replay FW_CLAIM_OLD): the claim rule beside held pixels as before 2026-10-20 - nothing within 2
    // rendered px of a held pixel claims - to trace what the current one changes.
    void set_claim_rule_old(bool on) { claim_rule_old_ = on; }  // (uncovered areas: the fill looks out to 128 render px)
    void set_infill_mirror(bool on) { infill_mirror_ = on; }  // (uncovered areas: the far surface mirrored at its edge)
    void set_memory_margin(bool on) { memory_margin_ = on; }  // (the memory takes nothing within 2 render px of what is held)
    void set_behind_own_share(bool on) { behind_own_share_ = on; }  // (ow_behind's steps at the far surface's own share: see ow_behind)
    // (this frame's projection differs from the one before - a zoom: what the camera carries learns nothing from it, see
    // share_measure_at's flag 1024; zoom_freeze on by default - Cyberpunk seq_2: the gun leaving aim while walking held whole
    // instead of torn, error -0.4%, false edges -1.2%)
    void set_projection_changed(bool on) { projection_changed_ = on; }
    void set_zoom_freeze(bool on) { zoom_freeze_ = on; }
    void set_flow_stamps(bool on) { flow_stamps_ = on; }  // (development: see kPassFlowStart)
    void set_share_stamps(bool on) { share_stamps_ = on; }  // (development: see kPassAnalyzeOnly)
    void set_ui8_force(bool on) { ui8_force_ = on; }  // (development: the HUD-less picture's layer in 8 bits whatever the picture)
    void set_orbit_kind(bool on) { orbit_kind_ = on; }  // (under the orbit, carried by the analysis too - on by default: see cs_share_up, flag 64)
    void set_orbit_centre_turn(bool on) { orbit_centre_turn_ = on; }  // (the orbit's centre measured against the turn: see share_measure_at, flag 512)
    // (development: the claims of an earlier refresh of the same frame used again - see own_warp's reuse_claims)
    void set_claims_reuse(bool on) { claims_reuse_ = on; }
    void set_ret_cells_old(bool on) { ret_cells_old_ = on; }  // (development: the sight cells by the loop - see cs_ret_cells_flat)
    // (development: the reused claims looked up by the camera's turn alone, as before the lookup by depth - see ow_claims_uv)
    void set_claims_turn_only(bool on) { claims_turn_only_ = on; }
    // Development (dev/warp_replay's bench): the claim rules kept between warps without split queues too - the caller does
    // not change the shown frame's textures in between.
    void set_beside_kept(bool on) { beside_kept_ = on; beside_valid_ = false; }
    // Development: a refresh between two game frames (the same shown frame as the last warp) warped at the game's
    // resolution - one pixel of each 2x2 block - and scaled up; held pixels and the UI layer at full resolution.
    void set_lowres_between(bool on) { lowres_between_ = on; }
    // Development: the no-warp mask's boundaries smoothed - see cs_mask_smooth.
    void set_mask_smooth(bool on) { mask_smooth_ = on; }
    // Development: the claim rule beside held characters and weapons off (the HUD keeps it) - see ow_beside_held.
    void set_claims_beside_held(bool on) { claims_beside_held_ = on; }
    // Development: beside a held character the claim rule only once a pixel has moved a rendered pixel (1) or half (2) - cs_warp_claim.
    void set_beside_moved(int mode) { beside_moved_ = mode; }
    // Development: dithered screen edges without their band inside the picture (the warp there) - see ow_dither_warped.
    void set_edge_dither_band(bool on) { edge_dither_band_ = on; }
    // Development: the attached rule by the share a spot takes (its band's times its own), not its own against its band - cs_share_up.
    void set_att_absolute(bool on) { att_absolute_ = on; }
    // The held weapon and hand shown where they were frames_back game frames before the shown frame (0..1), along their own
    // motion - the moment the camera's position is shown for (PoseModel::position_frames_back); off: as the frame has them.
    // (development: the memory's hidden scenery relit by the light's change seen around it - cs_mem_ratio. RE Requiem seq_2
    // -0.4% error, but the synthetic suite, no moving light, worse behind objects +2-5% and strafing +5-34%: off)
    void set_mem_relight(bool on) { mem_relight_ = on; }
    void set_dither_holes(bool on) { dither_holes_ = on; }  // (development: what no frame has dithered - see ow_scene_from)
    void set_share_scenery(bool on) { share_scenery_ = on; }  // (see cs_share_up, flag 262144)
    void set_held_between(bool on, float frames_back) { held_between_ = on; held_back_ = frames_back; }
    // Object interpolation (Settings::object_interp, A/B): whatever the analysis finds not scenery - a third-person character,
    // other things moving on their own - at the same moment too: each spot back along what its motion has over the shares the
    // warp applies (cs_share_resid, spread over the thing and read per rendered pixel: ow_own - the passes of set_warp_ahead,
    // which carried it on past the frame; here back between the frame before and this one). Not what set_held_between shifts
    // already (the near weapon and hands, each pixel by its own vector). On: the residual passes run at every intake.
    // mode 1 (shift): drawn from the shown frame alone, the scenery ahead of a mover stretched into the strip it leaves.
    // mode 2 (blend): the shown frame and the one before it blended along each pixel's motion to the previous frame (kPToPrev,
    // cs_to_prev), the strip a mover leaves taken from the frame before - see ow_two_frames. The frame before: with split
    // queues the set the intake writes next, read in place until it does (back_valid_); otherwise copies made as the next
    // frame is taken in (kPPrevCol, kPPrevTo).
    void set_objects_between(int mode, float frames_back) { objects_between_ = mode != 0; objects_blend_ = mode == 2; objects_back_ = frames_back; }
    // (whether the frame taken in next follows the one before it with none left out - set before ingest; mode 2 blends only then)
    void set_frames_consecutive(bool on) { frames_consecutive_ = on; }
    // (whether the shown frame has what set_objects_between draws from: made only with the game's own motion vectors)
    bool objects_ready() const { return objects_between_ && shown(kPOwnMove).texture != nullptr; }
    // MotionReference (development, FW_MOTION_REF): what moves with the screen, not the world, by the game's vectors against the
    // camera alone - kept off the camera's warp and shown along its own motion between game frames (cs_ref_pick)
    void set_motion_reference(bool on) { motion_ref_ = on; }
    // (for the log: warps since the last call, of them with the weapon moved, the frames back on those, and why not otherwise)
    struct HeldStats { unsigned warps = 0, shifted = 0, off = 0, no_texture = 0, no_mask = 0, at_zero = 0, sums = 0; double back = 0; };
    HeldStats take_held_stats() { const HeldStats s = held_stats_; held_stats_ = {}; return s; }
    // The motion estimate's textures released (once the game gives its own motion vectors; made again if needed).
    void release_own_motion() { for (const PrivateId id : {kPLumaA, kPLumaB, kPFeat, kPFlowA, kPFlowB}) if (private_[id].texture) retire(id); }
    void set_ui_tiles_off(bool on) { ui_tiles_off_ = on; }  // (development: the HUD layer read everywhere - see ow_ui_at)
    void set_rim_mode(int m) { rim_mode_ = m; }  // (scenery not stretched onto a nearer edge: see ow_rim; 2 by default)
    void set_outline_wide(bool on) { outline_wide_ = on; }  // (the held outline two render pixels wide)
    void set_carried_edge(bool on) { carried_edge_ = on; }  // (held carried pixels beside a slightly moving carried one: not held)
    // (dev, key ContinuousWarp: the continuous warp - no gaps by construction, nothing held but the HUD; see ow_tether and
    // dev/plan_continuous_warp.md)
    void set_tether(bool on) { tether_ = on; }
    // (each pass's work only where it can change its result - the halo of the blend's movers, the mask away from the HUD and the
    // carried: groups that provably write a constant write it and stop. The same output bit for bit; off for the A/B - the feature test)
    void set_pass_limits(bool on) { pass_limits_ = on; }
    // (a variant - the feature test: the frame before mixed in only where something moves on its own within reach; needs the pass
    // limits' tiles - see cs_to_prev)
    void set_blend_near_movers(bool on) { blend_near_movers_ = on; }
    // (the solve's first step in blocks, 64 by default; the feature test's variant starts nearer - see own_warp)
    void set_tether_first_step(int step) { tether_first_ = step; }
    // (a variant - the feature test: the solve's steps chosen per area, far ones only where a large tear has to be spread - see
    // cs_tether_need; the default passes only, in place of the first step and the schedule)
    void set_tether_adaptive(bool on) { tether_adapt_ = on; }
    // (blocks with no tear within reach - see cs_tether_need - left as they are by the solve's passes: on by default, the
    // default passes only; off with the pass limits in the feature test, FW_TETHER_SKIP=0 in seq_replay. 35-50% of the solve's
    // GPU time, synthetic benchmark no region worse - 2026-11-20)
    void set_tether_skip(bool on) { tether_skip_ = on; }
    // (the learned HUD detection alone: where nothing is learned, one pixel of each 2x2 a frame, turning - see cs_hud_count; on by
    // default, FW_HUD_SPARSE_OFF in seq_replay)
    void set_hud_sparse(bool on) { hud_sparse_ = on; }
    // (passes at each coarse step, index log2(step) - 64 at 6 .. 4 at 2; -1 the default count. Shipped: 8 x 2, 4 x 3 since
    // 2026-11-20 - the far steps' passes spent near: the synthetic pictures better beside the weapon, net error -23; in game no
    // visible difference (AC6, Cyberpunk). seq_replay FW_TETHER_SCHED overrides, "64:1,32:1,16:1,8:1,4:1" the old one)
    void set_tether_schedule(const int (&iters)[7]) { for (int i = 0; i < 7; ++i) tether_sched_[i] = iters[i]; }
    void set_tether_iterations(int coarse, int fine, int fine_from) { tether_iters_ = coarse; tether_iters_fine_ = fine; tether_fine_ = fine_from; }  // (dev: the solver's passes per step)
    bool tether() const { return tether_; }
    // (development, dev keys TetherLimit / TetherWidth: the continuous warp's stretch limit, a quarter px a px per step of
    // `quarters` (0: 0.5 as always), and the band's width cap in 16 output px at 1080p per step of `width16` (0: none) - see
    // tether_limit_at, dev/PLAN_tether_band.md)
    // (`detail`: flat blocks' limit up to 1 + detail times - TetherDetail)
    void set_tether_limit(int quarters, int width16, int detail = 0) { tether_limit_code_ = std::uint32_t(std::clamp(quarters, 0, 15) | std::clamp(width16, 0, 15) << 4 | std::clamp(detail, 0, 15) << 8); }
    // (development, Feature test kDevTetherDither, 2026-11-28: the field decides what holds, nothing shown stretched - the gaps
    // dithered; see ow_scene_from. Rides on the stretch limit's code, bit 12 - tether_code)
    void set_tether_dither(bool on) { tether_dither_ = on; }
    std::uint32_t tether_code() const { return tether_limit_code_ | (tether_dither_ ? 4096u | tether_span_bits_ : 0u); }
    // (the gap's fill with set_tether_dither, 0..3 - see ow_scene_from, dev/PLAN_tether_dither_fill.md; development FW_TETHER_FILL)
    // (4 the steady fill, 5 push-pull, 6 both - dev/PLAN_fill_visibility.md; read from groups_x's high bits, see ow_fill_mode)
    // (7 the steady fill carried across game frames too - dev/PLAN_fill_visibility.md part 5)
    void set_tether_fill(int mode) { tether_fill_ = std::clamp(mode, 0, 8); }  // (8 ghosting: the mover stretched into the gap)
    // (fill 7: the shown frame's clip -> the camera of the last refresh that warped, row vectors - main.cpp; nullptr: none)
    void set_fill_cross(const float* m) { fill_cross_ok_ = m != nullptr; if (m) std::memcpy(fill_cross_, m, sizeof(fill_cross_)); }
    // (the outline the test keeps as the field places it - see ow_tether_outline: 0 within 2 rendered px, 1 within 1, 2 none)
    void set_tether_outline(int o) { tether_outline_ = std::clamp(o, 0, 3); }  // (3: 1 px, movers only - see ow_tether_outline)
    void set_tether_block(int b) { tether_block_ = b; }  // (dev: the solve's block in rendered px, 0 by the render size - and by speed)
    void set_seek_layer(bool on) { seek_layer_ = on; }  // (the search pass with a sight-reticle layer too - see ow_seek; off: the full warp)
    // (the progressive work that gives the same picture bit for bit - the pick in 4 x 4 pieces, the sight search near the centre:
    // off, each as before - the "Progressive work" box)
    void set_progressive_exact(bool on) { progressive_exact_ = on; }
    void set_seek_rim(bool on) { seek_rim_ = on; }  // (the continuous warp's rim rule - see ow_seek_rim; the "Progressive work" box)
    // (development, dev/PLAN_exact_camera_motion.md step 0: XPAR's own motion estimate refined only down to level k - the finer
    // levels take the coarser one's displacements as they are; 0 = every level, as shipped)
    void set_flow_stop(int k) { flow_stop_ = k; }
    // (development, dev key LayerCheckMotion: the game's HUD layer checked where there is no upscaler output to check it against -
    // by the scenery's motion under it: a HUD stays on the screen, a layer of the 3D picture moves with the scenery. See cs_layer_check)
    void set_layer_check_motion(bool on) { layer_check_motion_ = on; }
    // (UiTagHdr - dev/PLAN_hdr_hudless.md, on by default: an 8-bit UI layer from the game's tags beside a HUD-less picture, on an HDR
    // picture, left out - the layer taken from the HUD-less picture and the frame instead, in the frame's own encoding)
    void set_ui_tag_hdr_skip(bool on) { ui_tag_hdr_skip_ = on; }
    // (development, same plan: with XPAR's own motion estimate and the camera known, fill_from_camera gives the scenery the
    // camera's motion - the estimate's kept where it moves on its own, see cs_camera_fill flag 1)
    void set_camera_scenery(bool on, float gate_px = 2.0f, bool by_confidence = false) { camera_scenery_ = on; camera_scenery_gate_ = gate_px; camera_scenery_conf_ = by_confidence; }
    void set_flow_light(bool on) { flow_light_ = on; }  // (XPAR's own motion estimate with fewer refinements - see estimate_flow; off by default since 2026-11-25: dev key FlowLight=1)
    void set_tether_by_speed(bool on) { tether_by_speed_ = on; }  // (the blocks by the picture's speed - see own_warp; dev key FieldBlocksBySpeed, =0 off)
    void set_carried_free(bool on) { carried_free_ = on; }  // (dev: carried pixels - share ~0 - not held by the warp)
    void set_outlines_held(bool on) { outlines_held_ = on; }  // (the mask's outlines and sights, 0.95: held, or warped as carried)
    void set_own_depth_blind(bool on) { own_depth_blind_ = on; }  // (own motion spread over a character at any distance)
    // Sequence recording (development, see record_frame): queue the frame just taken in; collect finished ones.
    static constexpr int kRecSlots = 16;  // (with frame generation up to 5 a game frame: the frame, 3 generated images, a display)
    bool record_frame(std::uint64_t tag, bool ui);
    // (and the game's generated image i of the frame just taken in, as the game made it - before prepare_generated takes the
    // UI out - shrunk as the frame's picture is; seq_replay hands it over as the add-on does)
    bool record_generated(std::uint64_t tag, int i);
    // (and what the warp just drew, shrunk as the frame's picture is - after own_warp, on the refresh's list: tag, the game frame shown)
    bool record_output(std::uint64_t tag);
    // ...a window of it at full size (crop w x h at x0, y0 of the output), or of the picture the warp read last (source) -
    // Page Down's clips: every refresh, fine detail kept
    bool record_crop(std::uint64_t tag, bool source, std::uint32_t x0, std::uint32_t y0, std::uint32_t w, std::uint32_t h);
    bool take_recorded(RecordedFrame& out);
    bool recording_in_flight() const { for (const auto& r : rec_) if (r.state.load() != 0) return true; return false; }  // (debug: the warp writes the way it found each pixel - see ow_path)
    void set_warp_stop(int stage) { warp_stop_ = stage; }
    // The character/weapon by how much of the camera's turn each spot follows (Settings::follow_share): measured on every
    // game frame with depth and motion, before the mask (build_no_warp_mask with share). whole_motion: against the camera's
    // whole motion (the warp turns around an orbit), otherwise its turn alone. reset_share: start over.
    // share_mode: 0 one share; two shares (Settings::share_from_input) - 1 this frame's turn was the input's, 2 the rest's.
    void follow_share(const IngestedSource& src, const float clip_to_prev_clip[16], bool scale_valid, bool depth_inverted, bool whole_motion,
                      int share_mode = 0);
    void reset_share() { share_reset_ = true; }
    // (replay: the sight reticle layers made up front, as once a sight's window has been seen - see ret_layers_ready)
    void prepare_ret_layers(std::uint32_t w, std::uint32_t h);
    // Diagnostics (recorded diagnostics: share.csv): per game frame, what the near-camera spots (first-person weapon, a car's
    // interior) learn their share from - see cs_share_measure's [288, 300). frame: the game frame being measured.
    struct ShareDiag { std::uint64_t frame = 0; int mode = 0; std::int32_t v[12] = {}; float band_a[12] = {}, band_b[12] = {}; };
    void set_share_diag(bool on, std::uint64_t frame) { share_diag_ = on; share_diag_frame_ = frame; }
    std::vector<ShareDiag> take_share_diags() { std::vector<ShareDiag> d; d.swap(share_diags_); return d; }
    std::uint32_t warp_rest_blocks();  // (replay: the blocks the last warp left for the full warp)  // (replay timing: the warp stopped after stage 1 claims, 2 lean)
    std::uint32_t grow_cells() const { return grow_cells_; }
    void set_grow_cells(std::uint32_t n) { grow_cells_ = n; }  // (replay: no frame ring to read the count back)
    bool learning_stalled() const { return learning_stalled_; }
    // Whole characters held (option), once per game frame after analyze_motion: what has stayed in place on screen lately
    // while the camera moved (cs_still) is attached, and so is what moves on its own, touches it at about the same distance
    // and has stayed in place too (cs_obj_join) - the character's swinging limbs, not the grass or walls it passes.
    void hold_characters(const IngestedSource& src, const float clip_to_prev_clip[16], const float view_to_clip[16], bool scale_valid,
                         bool depth_inverted);
    void reset_still() { still_reset_ = true; }
    // The check of the game's HUD layer (see layer_trust_): its verdict, and starting it over (another texture taken as
    // the layer, or the option turned off).
    int layer_trust() const { return layer_trust_; }
    double layer_drawn_over_share() const { return layer_covered_ ? double(layer_drawn_over_) / double(layer_covered_) : 0.0; }
    void reset_layer_trust() { layer_trust_ = 0; layer_covered_ = layer_drawn_over_ = layer_frames_ = 0; layer_taken_ = false; }
    // (frames without the layer show no HUD: checked, or taken unchecked - see build_no_warp_mask's hidden)
    bool layer_hides_hud() const { return !layer_learned_ && (layer_trust_ == 1 || (layer_trust_ == 0 && layer_taken_)); }
    // (for the log while it runs: frames checked, the share of the screen the layer covers on them, of it drawn over)
    std::uint64_t layer_frames_checked() const { return layer_frames_; }
    double layer_cover_share() const { return layer_frames_ && layer_frame_samples_ > 0 ? double(layer_covered_) / (double(layer_frames_) * layer_frame_samples_) : 0.0; }
    // The motion seen in the picture between the previous game frame and this one (XPAR's own motion estimation,
    // without replacing the game's motion vectors). False: none this frame (no previous picture).
    bool picture_motion();
    // HUD learning: this game frame's probe scored against the previous one of the same candidate (tiles of 16 px:
    // the same spot on the screen, and where the camera's motion brings the scenery from); the scores so far, per
    // candidate, for the log.
    void score_hud_probe(const IngestedSource& src, const float clip_to_prev_clip[16], bool camera_cut);
    std::string hud_learn_report() const;
    // The pick of the candidates scored so far (0: none), and the learned point that stopped behaving like a HUD (0: none).
    std::uint32_t hud_learn_pick() const;
    std::uint32_t hud_learn_fail() const { return hud_rules_.fail(); }
    const fw::hudlearn::Rules& hud_learn_rules() const { return hud_rules_; }  // (pipeline test)
    // The panel's Relearn: everything learned about the candidates starts over (scores, points set aside, the point in use) - and
    // all else learned of the game's HUD, as on a fresh start: the layer's check and trust, its colour fit and blend space, the
    // detected HUD map (user 2026-11-26: "relearn button should make xpar forget everything as if it was a fresh start").
    void hud_learn_forget();
    void set_probe_csv(std::FILE* f) { probe_csv_ = f; }  // (diagnostics: one row per probed game frame - see hud_learn_rules.hpp)
    // Keep a copy of the previous game frame's colour at each ingest (background for uncovered areas).
    void set_keep_previous_colour(bool on) { keep_previous_ = on; if (!on) previous_valid_ = false; }
    bool take_motion_fit(MotionFit& fit);
    // HUD learning per game frame since the last call (read back a few frames later).
    HudStats take_hud_stats() { const HudStats s = hud_stats_; hud_stats_ = {}; return s; }
    // Once per new game frame (after analyze_motion): the no-warp mask.
    // hud: the HUD (games without HUD layers) - pixels that stay unchanged while the camera moves the
    // scene under them (needs the previous colour, see set_keep_previous_colour), or from the upscaler's
    // output when the source has it; attached: the motion analysis knows which pixels move with the
    // camera (the motion-vector scale is known); keep_attached: keep those unwarped (third-person
    // character, first-person weapon); combined: with the upscaler's output, HUD only where the pixels do
    // not follow the world while the camera moves (needs the previous colour); fill: with the upscaler's
    // output, also predict the scene behind the HUD for the own warp. Returns the R8 mask at output
    // resolution, kept for the frame's outputs.
    ID3D12Resource* build_no_warp_mask(const IngestedSource& src, const float clip_to_prev_clip[16], bool hud, bool attached,
                                       bool keep_attached, bool depth_inverted = true, bool combined = false, bool fill = false,
                                       int stretch = 0,  // render px the scenery around the character/weapon stretches over (0: off)
                                       bool reticles = false, bool share = false);  // sight reticles drawn without depth: their layer for the warp (option, see cs_ret_layer)
    // Camera estimation (games without a camera): motion vector (raw) and depth on a grid over the render
    // rect, 4 floats per sample (mv.x, mv.y, depth, valid). Submits the frame's work so far and waits.
    bool sample_motion(const IngestedSource& src, std::uint32_t grid_w, std::uint32_t grid_h, std::vector<float>& out);
    // The same in two steps, without waiting: records the sampling and its readback on the current list;
    // once that work has completed on the GPU, read_motion_samples returns them.
    bool record_motion_samples(const IngestedSource& src, std::uint32_t grid_w, std::uint32_t grid_h);
    bool read_motion_samples(std::vector<float>& out);
    float last_flush_ms() const { return last_flush_ms_; }  // how long sample_motion waited for the GPU
    DXGI_FORMAT swap_format() const { return swap_format_; }
    // (development, TestBench: the next presented picture copied into `dest` - a shared texture of the back buffer's size and format -
    // and `fence` signalled to `value` once it is done; one refresh only)
    void set_bench_copy(ID3D12Resource* dest, ID3D12Fence* fence, UINT64 value) { bench_dest_ = dest; bench_fence_ = fence; bench_value_ = value; }
    float last_present_call_ms() const { return last_present_call_ms_; }  // how long the last Present call took (CPU)
    std::int64_t last_submit_qpc() const { return last_submit_qpc_; }   // when the last presented frame's work was submitted (as in last_timing)
    ID3D12Resource* no_warp_mask() const {
        if (split_) return shown_.mask ? front_[kPMask].texture.Get() : nullptr;
        return mask_ready_ ? private_[kPMask].texture.Get() : nullptr;
    }
    void reset_hud_detection() { reset_hud_ = true; hud_full_left_ = 16; mask_ready_ = false; shown_.mask = false; mem_last_ = -1; flow_previous_ = false; }

    // Test/diagnostic helper: synchronously reads back the warped output (RGBA16F) or private backbuffer.
    // which: 0 the game's frame, 1 the warped output, 2 the upscaler's output (scene before HUD).
    // (10-12: the picture, depth and motion vectors kept by stash_source; 13: own motion estimation's displacements;
    // 14: the HUD-less picture kept; 15-18: the second kept set's picture, HUD-less picture, depth and motion vectors;
    // 19: the game's HUD-less picture; 29-31: XPAR frame generation's motion, claims of this frame (last image) and on
    // the previous frame)
    bool read_back(int which, std::vector<std::uint16_t>& pixels, std::uint32_t& w, std::uint32_t& h);
    // Development (warp_replay): the reverse - half-float RGBA written into texture `which` (read_back's numbering) of the
    // same size, in its own format (R8 / R16 / RGBA16 unorm or float). A capture's mask and share replayed as the game had them.
    bool write_back(int which, const std::vector<std::uint16_t>& pixels, std::uint32_t w, std::uint32_t h);
    // Diagnostics: keeps a copy of the current game frame's picture (and HUD-less picture), depth and motion
    // vectors on the GPU (a few milliseconds, nothing is read back), so a capture taken on a later game frame
    // holds consecutive ones. Two sets: 0 is read back as 10-14, 1 as 15-18.
    void stash_source(int set = 0, bool hudless = false);
    // The capture's copies released once it is written (8 textures at output and render size).
    void release_stash();
    // The presenter's textures, largest first (name WxH MB), and their total; for the log.
    std::string memory_report();
    // Development (the intake in the game, step 2a): with split queues, reads across the seam between the intake and the warp
    // since set_split - the warp (context 0) reading a texture the intake (context 1) writes, other than the shown set; the
    // intake reading the shown set; the intake reading a texture the warp writes. Empty when nothing crossed.
    std::string seam_report() const;
    std::uint32_t seam_faults() const;  // (the warp's reads of the set the intake writes, stale reads, tables naming it: 0 or a fault)
    void set_seam_clobber(bool on) { seam_clobber_ = on; }
    void set_seam_audit(bool on) { seam_audit_ = on; }
    // The intake in the game, step 2b: the shown set handed from the Renderer that takes frames in to one that only warps,
    // through shared handles (in one process for now - seq_replay FW_HANDOFF). share_sets: the set's textures made shareable
    // (before any is made). export_shown (split queues, after show_intake): the shown set's textures and what the warp
    // reads with them. import_shown (warp_only): opens them (once per texture) as its shown set.
    struct SharedSetTex { std::int32_t id = -1; std::uint64_t gen = 0; HANDLE handle = nullptr; std::uint32_t w = 0, h = 0; std::int32_t format = 0; };
    static constexpr int kMaxSetTex = 40;
    struct SetExport {
        SharedSetTex tex[kMaxSetTex];
        int count = 0;
        std::uint8_t meta[96] = {};   // (FrameMeta)
        std::uint8_t info[32] = {};   // (SetInfo of the shown set)
        std::uint64_t serial = 0;
    };
    void set_share_sets(bool on) { share_sets_ = on; }
    // (across processes: the handles named as the slots' textures are - object_name(pid, session, "set", -1, id, generation) -
    // so the other side opens them by name; import_shown with the intake side's pid and session opens them so)
    void set_share_names(DWORD pid, std::uint64_t session) { share_pid_ = pid; share_session_ = session; }
    DWORD share_pid_ = 0;
    std::uint64_t share_session_ = 0;
    // (the sets change hands - this renderer's own and the ones handed over never mix: all of them let go of, once the GPU is past
    // them. After wait_idle)
    void set_warp_only(bool on);
    void drop_sets();  // (every set let go of, once the GPU is past it - and the values that go with them)
    bool warp_only() const { return warp_only_; }
    // (the refresh queue's fence: the last value signalled - every warp recorded so far is before it - and the value completed)
    std::uint64_t warp_fence_signaled() const { return fence_values_[0]; }
    std::uint64_t warp_fence_completed() const { return fences_[0] ? fences_[0]->GetCompletedValue() : 0; }
    // (step 2c: the intake's work submitted to another queue of this device - the game's present queue, its lists' type -
    // instead of the presenter's own; nullptr: its own again. Only while no intake is in flight - wait_idle first)
    bool set_intake_queue(ID3D12CommandQueue* queue);
    // (the intake in the game, development - IntakeAtPresent: the intake's work on the game's queue sent at the game's present -
    // from the game's thread, between its frames - not when it is recorded. Recorded as before; its waits, list and signal kept
    // until flush_at_present, called from the game's present. Before set_intake_queue)
    void set_intake_at_present(bool on) { intake_at_present_ = on; }
    bool intake_at_present() const { return intake_at_present_; }
    void flush_at_present();
    // (since the last call: intake submissions sent at a present, and how long they waited for it on average, ms)
    std::pair<std::uint32_t, double> take_deferred_stats();
    void set_intake_direct(bool on) { intake_direct_ = on; }  // (before init: the intake's lists DIRECT, as in the game - to run on a graphics queue)
    bool intake_direct_ = false;
    bool export_shown(SetExport& out) const;
    bool import_shown(const SetExport& in, DWORD pid = 0, std::uint64_t session = 0);
    std::string handoff_report() const;  // (warp_only: textures bound that it neither made nor was handed - none expected)
    // Development (step 2a): three sets with split queues - written, shown, shown before (see back_). Before set_split.
    void set_three_sets(bool on) { if (!split_) three_sets_ = on; }

private:
    struct Private {
        ComPtr<ID3D12Resource> texture;
        std::uint32_t width = 0, height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    };
    enum PrivateId { kPBackbuffer, kPHudless, kPUi, kPDepth, kPMotion, kPZeroUi, kPOutput, kPObject, kPObjKindA, kPObjKindB, kPGen0, kPGen1, kPGen2, kPGenZ0, kPGenZ1, kPGenZ2, kPPrevious, kPHudScore, kPMask, kPScene, kPAttached, kPWorld, kPFill, kPMem0, kPMem1, kPMemZ0, kPMemZ1, kPRampRows, kPRamp, kPWarpMask, kPHudKind, kPStashColor, kPStashDepth, kPStashMotion, kPStashHudless, kPStash2Color, kPStash2Hudless, kPStash2Depth, kPStash2Motion, kPLumaA, kPLumaB, kPFeat, kPFlowA, kPFlowB, kPRetCells, kPRetEncl, kPRetA, kPRetB, kPRetLayer, kPHudLearned, kPHudTiles, kPWarpClaims, kPStill, kPGrowA, kPGrowB, kPProbe, kPProbeTilesA, kPProbeTilesB, kPShareA, kPShareB, kPShareT, kPShare, kPRetDirtyA, kPRetDirtyB, kPShareT2, kPShareHalf, kPRecColour, kPRecUi, kPShareResid, kPOwnMove, kPPaths, kPShareSeam, kPAttHist, kPMemVis, kPUiTiles, kPWarpBeside, kPWarpHeld, kPLowScene, kPMaskRaw, kPMemF0, kPMemF1, kPMemFZ0, kPMemFZ1, kPGunMove, kPMemRatio, kPMotionProbe, kPMotionGame, kPStencil, kPStenCellsA, kPStenCellsB, kPStenMask, kPStenGrowA, kPStenGrowB, kPStenAge, kPStenLumaA, kPStenLumaB, kPStenElig, kPStenFringeA, kPStenFringeB, kPDepthVA, kPDepthVB, kPMemMask, kPShareSm, kPShareSmA, kPRecOut, kPTetherA, kPTetherB, kPTetherT, kPTetherF, kPTetherP, kPGunFlag, kPOwnT, kPToPrev, kPPrevCol, kPPrevTo, kPFitPart, kPFit, kPTetherRA, kPTetherRB, kPOwnTiles, kPTetherN, kPTetherS, kPProbeFoot, kPLayerPrev, kPFillPrev, kPPush0, kPPush1, kPPush2, kPPush3, kPPush4, kPPush5, kPCount };

    // What the warp reads of a frame taken in besides its textures (the intake in the game, step 2a): with split queues
    // the shown frame's, made by the intake and handed over with the set (show_intake, set_split); the single queue reads
    // the intake's own values where it has no shown_ field. One block, so the exe can be handed it with the set.
    struct FrameMeta {
        bool mask = false, fill = false, stretch = false, share_mask = false, layer = false;
        PrivateId ret = kPRetA;
        int mem = -1;  // the background memory picture (kPMem0 + mem)
        bool game_vectors = false, flow_ui_masked = false, share_orbit = false, mem_front_valid = false;
        // (the layer's verdicts read back from the intake - see begin)
        bool blend_linear = false, layer_linear = false, layer_full = false;
        int layer_trust = 0;
    };
    FrameMeta shown_;
    FrameMeta made_meta() const;  // the intake's values for the frame it took in last (what show_intake hands over)
    // (development, the seam's check - set_seam_clobber: with split queues the intake's own values scrambled while a warp is
    // recorded, so a warp that reads one of them instead of the shown frame's changes its output)
    struct LiveValues {
        bool built_mask, mask_ready, fill_ready, stretch_built, share_mask_built, layer_built, game_vectors, flow_ui_masked, share_orbit, mem_front_valid;
        bool blend_linear, layer_linear, layer_full;
        int layer_trust;
        PrivateId ret_latest;
        int mem_pending, mem_last;
    };
    LiveValues live_values() const;
    void set_live_values(const LiveValues& v);
    bool seam_clobber_ = false;

    bool create_pipelines(std::string& error);
    std::string shader_report_;
    // The format a private copy of a game colour image is kept in: the game's own 4-byte format when it
    // holds the values exactly (10-bit, 8-bit, R11G11B10 float), half-float RGBA otherwise or when the GPU
    // cannot load/store that format in shaders. Half the memory traffic of half-float at the same values.
    DXGI_FORMAT colour_format(DXGI_FORMAT source);
    bool ensure_private(PrivateId id, std::uint32_t w, std::uint32_t h, DXGI_FORMAT format);
    // The textures the warp reads, kept twice with split queues (front_: the shown set).
    static bool shown_id(PrivateId id) {
        return id == kPBackbuffer || id == kPHudless || id == kPUi || id == kPDepth || id == kPMask || id == kPFill || id == kPWarpMask || id == kPShare || id == kPOwnMove || id == kPToPrev ||
               (id >= kPGen0 && id <= kPGenZ2) ||
               id == kPRetLayer || id == kPUiTiles || id == kPGunMove;
    }
    const Private& shown(PrivateId id) const { return split_ && shown_id(id) ? front_[id] : private_[id]; }
    void swap_shown(bool rotate = false);  // exchanges the two sets (and the per-texture descriptors); rotate: the three (three_sets_)
    void copy_shown_to_output();  // unwarped refresh with split queues (the shown frame as it is)
    ID3D12GraphicsCommandList* begin(int context);
    void execute();  // closes and submits list_ on its context's queue (with the waits it needs)
    void signal();   // signals its context's fence for the frame slot
    void transition(Private& p, D3D12_RESOURCE_STATES to);
    // (seam_report: which context wrote each private_ texture with split queues, and the reads that crossed)
    std::uint8_t seam_written_[kPCount] = {};
    std::uint32_t seam_warp_reads_[kPCount] = {}, seam_intake_front_[kPCount] = {}, seam_intake_warpmade_[kPCount] = {}, seam_stale_[kPCount] = {};
    bool seam_fresh_[kPCount] = {};  // (written by this intake so far - begin_intake clears it)
    bool shown_fresh_[kPCount] = {};  // (seam_fresh_ of the shown frame's intake - handed over at the swap)
    std::uint32_t seam_warp_stale_[kPCount] = {};  // (the warp reading a shown texture its frame's intake did not write)
    void seam_write(PrivateId id) { if (split_) { seam_written_[id] |= std::uint8_t(1u << context_); if (context_ == 1) seam_fresh_[id] = true; } }
    void seam_read(PrivateId id, bool front);
    // (development, the seam's audit - set_seam_audit: which texture each descriptor was last made for, and the warp's tables
    // naming a texture of the set the intake writes)
    bool seam_audit_ = false;
    std::unordered_map<UINT, ID3D12Resource*> desc_res_;
    std::uint32_t seam_desc_w_[kPCount] = {};
    UINT note_desc(UINT index, ID3D12Resource* r);
    void audit_table(UINT index, UINT count);
    bool seam_tool_ = false;
    // (step 2b - see export_shown: the shareable textures' handles by resource and a number per texture made; the warp side's
    // opened textures by that number; the textures it made itself; binds of ones it has not)
    bool share_sets_ = false, warp_only_ = false;
    struct ShareEntry { HANDLE handle = nullptr; std::uint64_t gen = 0; };
    std::unordered_map<ID3D12Resource*, ShareEntry> share_entries_;
    std::uint64_t share_gen_ = 0;
    std::unordered_map<std::uint64_t, ComPtr<ID3D12Resource>> opened_sets_;
    bool made_here_[kPCount] = {};
    std::uint32_t handoff_missing_[kPCount] = {};
    static bool handed_id(PrivateId id) {
        return shown_id(id) || (id >= kPMem0 && id <= kPMemZ1) || (id >= kPMemF0 && id <= kPMemFZ1) || id == kPRetA || id == kPRetB;
    }  // (read_back, write_back, the stash and the recorder: diagnostics, not counted)
    struct SeamTool { bool& on; explicit SeamTool(bool& b) : on(b) { on = true; } ~SeamTool() { on = false; } };
    ID3D12Resource* shared_texture(int slot, int kind, std::uint32_t generation);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu(UINT index) const;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu(UINT index) const;
    D3D12_GPU_DESCRIPTOR_HANDLE table(UINT index, UINT count);  // a copy of the table at index for this dispatch, in this allocator's bank
    void convert(ID3D12Resource* source, DXGI_FORMAT source_format, int slot, int kind, PrivateId target, std::uint32_t w, std::uint32_t h,
                 std::uint32_t source_w = 0, std::uint32_t source_h = 0);
    void create_swapchain_views();
    // HUD in this frame from the upscaler's output (into the HUD score texture, 1 = HUD).
    bool detect_hud_from_scene(const struct XConstants& base, bool fill, PrivateId out = kPHudScore);
    void set_x_srv(UINT index, PrivateId id, bool from_shown = false);
    void set_x_srv_back(UINT index, PrivateId id);  // (the set shown before - three_sets_)
    void set_x_uav(UINT index, PrivateId id);
    // (args: dispatched from that buffer at args_offset instead, ExecuteIndirect)
    void x_dispatch(ID3D12PipelineState* pso, const void* constants, UINT srv_table, UINT uav_table, UINT groups_x, UINT groups_y,
                    ID3D12Resource* args = nullptr, UINT64 args_offset = 0);

    // Two recording contexts: 0 the realtime (direct) queue, 1 the intake (compute) queue with split
    // queues. Frame slots 0-2 belong to context 0 and 3-5 to context 1 (allocators, readbacks, timing).
    static constexpr int kRing = 6;
    ComPtr<ID3D12Device> device_, external_device_;
    ComPtr<ID3D12CommandQueue> queue_, iqueue_;
    struct DeferredIntake {
        ComPtr<ID3D12CommandList> list;
        std::uint64_t game_wait = 0, release_wait = 0, signal = 0;
        std::int64_t recorded_qpc = 0;
    };
    bool intake_at_present_ = false;
    std::mutex deferred_mutex_;
    std::vector<DeferredIntake> deferred_;
    std::uint32_t deferred_sent_ = 0;
    double deferred_wait_ms_ = 0;
    void send_deferred_locked(ID3D12CommandQueue* q);
    ComPtr<ID3D12CommandQueue> outside_iqueue_;  // (set_intake_queue: the game's own queue - the intake in the game, step 2c)
    ComPtr<ID3D12CommandAllocator> allocators_[kRing];
    ComPtr<ID3D12GraphicsCommandList> list_, lists_[2];
    ComPtr<ID3D12Fence> fences_[2];
    // (the intake between the warps - see set_intake_gate: warp_fence_ counts the refreshes submitted, gate_requested_ the latest
    // one an intake piece waits for; released by hand when no refresh comes - wait_idle, release_intake_gate)
    ComPtr<ID3D12Fence> warp_fence_;
    std::uint64_t warps_signaled_ = 0, gate_requested_ = 0;
    bool quiet_skips_ = true, one_piece_ = true;
    std::uint32_t quiet_skipped_ = 0;
    bool gate_on_ = false;
    bool log_stamps_ = true;
    std::int64_t gate_tick_ = 0, gate_period_ = 0, gate_last_end_ = 0, last_refresh_qpc_ = 0;
    int gate_piece_ = 0;
    int piece_of_slot_[kRing] = {};
    double piece_ema_[4] = {}, warp_ema_ = 0.0;
    std::uint32_t gate_gaps_[5] = {}, gate_released_ = 0;
    void signal_refresh();
    void release_intake_gate();
    HANDLE fence_event_ = nullptr;
    std::uint64_t fence_values_[2] = {}, frame_values_[kRing] = {};
    int context_ = 0, ring_pos_[2] = {0, 0};
    std::uint64_t timestamp_frequencies_[2] = {1, 1};
    bool split_ = false;
    std::uint64_t pending_show_ = 0;   // intake fence value after which the written set can be shown
    std::uint64_t release_wait_ = 0;   // realtime fence value the intake waits for before rewriting (swap)
    bool built_mask_ = false, stretch_built_ = false;
    bool share_mask_built_ = false;  // (the warp reads the shares and the HUD mask, no warp mask - ow_mask_at)
    // Own motion estimation (games that give depth but no motion vectors): fills the motion texture from
    // the picture of this game frame and the previous one. Called by ingest, between the depth and the
    // motion samples.
    // The game's vectors drawn only on what moves on its own (Shared::motion_partial): the raw value where nothing is drawn, and their units in px of the depth.
    struct PartialMotion { float clear[2]; float scale[2]; };
    // 1: estimated; 0: no previous picture yet (motion written as none); -1: its textures could not be made (nothing written)
    // from: the picture read - the frame, or its HUD-less picture
    int estimate_motion(DXGI_FORMAT colour, bool write_motion = true, const PartialMotion* game = nullptr, PrivateId from = kPBackbuffer);
    PrivateId flow_from_ = kPBackbuffer;  // (the picture the brightness pyramid of the frame before was read from)
    int flow_luma_ = 0;            // which brightness pyramid holds the previous frame
    bool flow_previous_ = false;   // ...and whether it does (false: no motion this frame)
    bool own_motion_ = false;      // the current frame's motion vectors are XPAR's own (samples: confident ones only)
    int flow_stop_ = 0;
    bool camera_scenery_ = false;
    float camera_scenery_gate_ = 2.0f;
    bool camera_scenery_conf_ = false;
    bool partial_motion_ = false;  // ...the game's where it drew them, XPAR's own elsewhere (kPMotionGame: the game's as drawn)
    float partial_clear_[2] = {};  // (the game's value where nothing is drawn)
    Rect2 last_depth_rect_{};      // (its depth's valid region)
    int mem_last_ = -1, mem_pending_ = -1;  // background memory buffer written last / of the frame to show (shown_.mem: read by the warp)
    ID3D12CommandQueue* intake_queue() const { return outside_iqueue_ ? outside_iqueue_.Get() : iqueue_.Get(); }
    ID3D12CommandQueue* context_queue() const { return context_ ? intake_queue() : queue_.Get(); }
    ComPtr<IDXGIFactory4> factory_;
    ComPtr<IDXGISwapChain3> swapchain_;
    ComPtr<IDCompositionDevice> dcomp_;
    ComPtr<IDCompositionTarget> target_;
    ComPtr<IDCompositionVisual> visual_;
    HANDLE waitable_ = nullptr;
    DXGI_FORMAT swap_format_ = DXGI_FORMAT_R8G8B8A8_UNORM;
    std::uint32_t width_ = 0, height_ = 0, frame_index_ = 0;
    const char* priority_name_ = "normal";

    ComPtr<ID3D12RootSignature> root_, root_x_, root_w_;
    // Passes with the second constant block and 10 SRVs (the XPAR warp and the moving objects).
    void w_dispatch(ID3D12PipelineState* pso, const void* constants, const float w[kWConstants], UINT table, UINT groups_x, UINT groups_y);
    void w_dispatch_indirect(ID3D12PipelineState* pso, const void* constants, const float w[kWConstants], UINT table, ID3D12Resource* args);
    bool ensure_warp_list(UINT ow, UINT oh);
    bool ensure_hud_gate();
    ComPtr<ID3D12PipelineState> cs_gen_depth_, cs_gen_unui_, cs_hudless_clear_, cs_hudless_count_, cs_hudless_score_, cs_hudless_fill_, cs_layer_hud_, cs_layer_check_clear_, cs_layer_check_, cs_layer_keep_, cs_obj_join_init_, cs_obj_join_, cs_obj_join_final_, cs_still_, cs_hold_fill_, cs_grow_init_, cs_grow_clear_, cs_grow_, cs_grow_final_, cs_copy4_;
    bool warp_splat_ = false;  // set_warp_splat
    bool rig_check_ = false;   // set_rig_check
    bool still_reset_ = false; // hold_characters: the score starts over
    // hold_characters' growing along depth: the held area's size on the half grid (read back), its buffers
    ComPtr<ID3D12Resource> grow_counts_, grow_readback_;
    bool grow_pending_[kRing] = {};
    std::uint32_t grow_cells_ = 0;
    // The learned HUD detection learning here (combined detection's confirmation, see build_no_warp_mask): frames learned
    // from of the last 300; stalled (fewer than a tenth, and before the first 300) - no confirmation.
    std::uint32_t learn_frames_ = 0, learn_learned_ = 0;
    bool warp_blocks_ = true;
    bool warp_paths_ = false;
    float warp_ahead_ = 0;
    int own_smooth_ = 3;
    int share_spread_ = 0;
    int att_cut_ = 2;
    int layer_faint_est_ = 1;
    bool infill_est_ = false, flow_ui_ = false, flow_ui_masked_ = false, flow_ui_off_ = false;  // (the motion estimate this frame: the HUD layer given / left out - fl_under_hud)
    unsigned mem_res_ = 2;
    bool ui_synth_last_ = false, colour_unblend_ = true, unblend_exact_ = false;  // (kPUi holds the layer cs_hudless_ui made from the last frame)
    bool share_whole_ = false, att_smooth_ = true, att_hist_valid_ = false, share_full_mask_ = false, mem_fringe_ = false, ui_from_hudless_ = true,  mem_vis_off_ = false, mem_pos_ = false, mem_nearest_ = false, share_seam_ = false, mem_age_old_ = false, mem_front_ = false, mem_static_ = false, mem_two_ = false, mem_front_valid_ = false, hud_keep_check_ = false, attached_est_ = false, ring_old_ = false, fill_inside_old_ = false, memory_scenery_ = false, attached_carried_ = true, chars_carried_ = false, splat_turns_ = true, own_carried_only_ = false, own_depth_blind_ = false, paths_capture_ = false, in_paths_ = false, outlines_held_ = true, outline_scenery_ = false, carried_free_ = false, carried_edge_ = true, outline_wide_ = false, memory_margin_ = true, infill_mirror_ = false, infill_memory_ = true, infill_wide_ = false, game_vectors_ = false, edge_dither_ = false, claim_rule_old_ = false, whole_pixels_ = true;
    int rim_mode_ = 2;
    bool claims_reuse_ = false, claims_valid_ = false, ui_tiles_off_ = false, claims_turn_only_ = false;
    std::uint64_t shown_serial_ = 0, claims_serial_ = ~0ull;
    // (the claim rules of the shown frame's rendered pixels - cs_warp_beside, kPWarpBeside - and what they were made with;
    // kept only with split queues, where the shown set does not change until the next swap - see own_warp)
    std::array<std::uint64_t, 7> beside_key_ = {};
    bool beside_valid_ = false, beside_kept_ = false, ret_cells_old_ = false;
    bool lowres_between_ = false, mask_smooth_ = false, claims_beside_held_ = false;
    int beside_moved_ = 0;
    bool edge_dither_band_ = true, att_absolute_ = false, held_between_ = false, gun_built_ = false, motion_ref_ = false, ref_built_ = false, ref_frac_built_ = false;
    float held_back_ = 0;
    bool objects_between_ = false;  // set_objects_between
    bool objects_blend_ = false;    // (mode 2: the two frames blended)
    bool frames_consecutive_ = false;
    // (what each set of shown textures holds - swapped with them: the frame's count, whether it follows the one before, and the
    // count kPToPrev was written at)
    struct SetInfo { std::uint64_t serial = 0, to_prev = ~0ull; bool consecutive = false; };
    SetInfo info_p_, info_f_, info_prev_, info_b_;  // (private_, front_, the copies' - single queue - and back_)
    bool colour_remade_ = false;  // (this intake made the picture's texture anew - see ingest)
    std::array<std::uint32_t, 6> consecutive_area_{};  // (the depth's rendered area and size of the frame taken in before - see ingest)
    std::uint64_t ingest_serial_ = 0;
    bool back_valid_ = false;       // (split queues: the set the intake writes next still holds the frame shown before - whole)
    bool warp_read_back_ = false;   // (the warp being recorded reads it: the intake waits for it - see signal)
    PrivateId warp_colour_ = kPBackbuffer, prev_colour_ = kPCount;  // (the picture the warp read last; the one kPPrevCol copies)
    void keep_previous_frame();
    float objects_back_ = 0;
    bool mem_relight_ = false, share_scenery_ = true, dither_holes_ = false;
    std::uint32_t motion_channels_ = 0, srv_motion_channels_ = 0;  // (SlotMeta::motion_channels now, and in the view made)
    int mem_last_frame_ = 1;
    HeldStats held_stats_;
    std::uint64_t last_warp_serial_ = ~0ull;
    bool seek_layer_ = true, progressive_exact_ = true, flow_light_ = false, seek_rim_ = true;
    std::uint32_t tether_limit_code_ = 0;  // (set_tether_limit)
    bool tether_dither_ = true;  // (set_tether_dither - on by default since 2026-11-29)
    std::uint32_t tether_span_bits_ = 0;
    int tether_outline_ = 3;  // (set_tether_outline - 1 px, movers only: the default since 2026-11-29)
    // (the steady fill: the last warp's camera, its game frame; the push-pull picture's game frame - see own_warp)
    ComPtr<ID3D12Resource> fill_mat_buf_;
    std::uint8_t* fill_mat_ptr_ = nullptr;
    float fill_prev_mat_[16] = {}, fill_cross_[16] = {};
    bool fill_cross_ok_ = false;
    std::uint64_t fill_prev_serial_ = 0, push_serial_ = 0;
    bool fill_prev_ok_ = false, push_valid_ = false;
    int tether_fill_ = 7;  // (set_tether_fill: steady across game frames - the default since 2026-11-29, the user's pick after the games)  // (the span tiles bound for the warp's test, its block - see ow_tether_quiet)
    std::uint64_t speed_serial_ = ~0ull;  // (set_tether_by_speed: the shown frame the blocks were decided for)
    float speed_last_v_ = 0.0f, speed_frame_v_ = 0.0f;  // (the view's move at the last warp; at the frame before's last, for this frame)
    std::array<std::pair<PrivateId, bool>, 27> warp_srv_ = {};  // (the warp table's SRVs as last set - set_x_srv)
    float claims_matrix_[16] = {};
    bool orbit_centre_turn_ = false, orbit_kind_ = true, share_orbit_ = false, projection_changed_ = false, zoom_freeze_ = true, ui8_force_ = false, flow_stamps_ = false, share_stamps_ = false;
    bool behind_own_share_ = false, tether_ = true, pass_limits_ = true, blend_near_movers_ = true;
    std::uint32_t hud_sparse_turn_ = 0;
    bool hud_marks_valid_ = false;  // (see cs_hud_count's flag 4096)
    int tether_iters_ = 1, tether_iters_fine_ = 4, tether_fine_ = 1, tether_block_ = 0, tether_first_ = 64, tether_adapt_ = false, tether_skip_ = true, hud_sparse_ = true, hud_full_left_ = 16, tether_by_speed_ = true, tether_sched_[7] = {-1, -1, 3, 2, 0, 0, 0};  // (8 x 2, 4 x 3 - see set_tether_schedule)
    // (the continuous warp's blocks' nearest pixels - kPTetherP, cs_tether_pick - and what they were picked from: once per shown frame)
    std::array<std::uint64_t, 5> tether_pick_key_{};
    bool tether_pick_valid_ = false;
    bool share_resid_built_ = false, shown_share_resid_ = false;
    struct RecSlot {
        ComPtr<ID3D12Resource> buffer[5];  // colour, depth, motion, coverage, stencil
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT foot[5] = {};
        std::uint32_t width[5] = {}, height[5] = {};
        bool has_stencil = false;
        std::uint64_t tag = 0, fence = 0;
        int context = 0;
        bool has_ui = false;
        bool output = false;  // (record_output: colour alone)
        int gen = -1;         // (record_generated: which generated image - colour alone)
        bool source = false;  // (record_output: the warp's source picture, not its output)
        std::atomic<int> state{0};  // 0 free, 1 queued on a list, 2 submitted (its fence known) - see take_recorded
    };
    RecSlot rec_[kRecSlots];
    int rec_next_ = 0;
    bool share_flip_ = false, share_reset_ = false, share_built_ = false, share_measured_ = false;
    float analyzed_mv_scale_[2] = {0.0f, 0.0f};  // (the game's vector -> uv of the last analyze_motion: the share passes read the vectors too)
    int warp_stop_ = 99;
    bool learning_stalled_ = true;
    std::uint32_t detection_idle_ = 0;  // game frames since the HUD was last detected (build_no_warp_mask)
    std::uint32_t scene_idle_ = 0;      // game frames since the upscaler's output last came (ingest)
    ComPtr<ID3D12PipelineState> cs_attached_, cs_ref_pick_, cs_ref_frac_, cs_depth_vec_, cs_mem_mask_, cs_share_weights_, cs_ref_raw_, cs_share_rows_, cs_share_cols_, cs_analyze_, cs_reduce_, cs_hud_, cs_hud_world_, cs_mask_, cs_clear_score_, cs_hud_count_, cs_clear_counts_, cs_hud_apply_, cs_hud_gate_, cs_sample_, cs_tint_, cs_hud_tiles_, cs_hud_spread_, cs_scene_clear_, cs_scene_accum_, cs_scene_finish_, cs_scene_tiles_, cs_scene_hud_, cs_scene_fill_, cs_scene_grey_, cs_scene_grey_finish_, cs_scene_wash_, cs_scene_wash_finish_, cs_own_warp_, cs_own_warp_reset_, cs_own_warp_lean_, cs_own_warp_seek_, cs_own_warp_args_, cs_own_warp_rest_, cs_warp_claims_clear_, cs_warp_claim_, cs_warp_beside_, cs_warp_held_, cs_own_warp_up_, cs_mask_smooth_, cs_memory_, cs_mem_ratio_, cs_mem_relight_, cs_gun_motion_, cs_gun_check_, cs_mem_vis_, cs_hudless_ui_, cs_hudless_keep_, cs_ui_tiles_, cs_layer_unblend_, cs_layer_seam_clear_, cs_ramp_rows_, cs_ramp_, cs_flow_luma_, cs_flow_feat_, cs_flow_search_, cs_flow_search_par_, cs_flow_lk_, cs_flow_median_, cs_flow_motion_, cs_flow_fill_, cs_camera_fill_, cs_probe_tiles_, cs_probe_clear_, cs_probe_score_, cs_share_measure_, cs_share_blur_, cs_share_bins_, cs_share_final_, cs_share_up_, cs_share_seam_, cs_att_hist_, cs_rec_down_, cs_share_resid_, cs_resid_blur_, cs_own_up_, cs_own_halo_h_, cs_own_halo_v_, cs_to_prev_, cs_fit_sums_, cs_fit_total_, cs_tether_init_, cs_tether_step_, cs_tether_fine_, cs_tether_final_, cs_tether_pick_, cs_tether_reach0_, cs_tether_reach_, cs_tether_need_, cs_tether_span_, cs_pp_init_, cs_pp_down_, cs_pp_up_;
    ComPtr<ID3D12PipelineState> cs_sten_clear_, cs_sten_hist_, cs_sten_cells_, cs_sten_flood_, cs_sten_apply_, cs_sten_count_, cs_sten_grow_init_, cs_sten_grow_, cs_sten_age_, cs_sten_close_, cs_sten_comp_clear_, cs_sten_comp_count_, cs_sten_comp_max_, cs_sten_prune_, cs_sten_luma_, cs_sten_elig_, cs_sten_fringe_, cs_sten_fringe_apply_;
    // Sight reticles (option): the passes, which history texture holds the latest layer, and whether the layer was
    // built for the frame taken in last / the shown one (see cs_ret_layer).
    ComPtr<ID3D12PipelineState> cs_ret_cells_, cs_ret_cells_flat_, cs_ret_enclose_, cs_ret_layer_, cs_ret_align_, cs_ret_pick_, cs_ret_args_, cs_ret_shift_;
    ComPtr<ID3D12Resource> ret_buf_;  // the reticle's tracking sums and the shift chosen (cs_ret_align)
    bool ret_flip_ = false, layer_built_ = false;
    PrivateId ret_latest_ = kPRetA;  // the sight reticles' layer the intake wrote last (shown_.ret: the shown frame's)
    ComPtr<ID3D12Resource> samples_, samples_readback_;
    UINT samples_count_ = 0;
    float last_flush_ms_ = 0;
    ID3D12Resource* bench_dest_ = nullptr;
    ID3D12Fence* bench_fence_ = nullptr;
    UINT64 bench_value_ = 0;
    float last_present_call_ms_ = 0;
    std::int64_t last_submit_qpc_ = 0;
    ComPtr<ID3D12Resource> hud_counts_, hud_readback_, scene_fit_, scene_stamps_readback_, hud_gate_args_;
    std::uint32_t hud_count_scale_[kRing] = {};  // (the camera check's counts per pixel counted - see build_no_warp_mask)
    // The game's HUD layer checked (cs_layer_check): 0 not yet, 1 a HUD (trusted: a frame without it shows no HUD), 2 not
    // a HUD (ignored, the HUD is detected). Counts every second pixel: covered, and of them drawn over the picture.
    ComPtr<ID3D12Resource> layer_counts_, layer_readback_, seam_counts_, seam_readback_;
    ComPtr<ID3D12Resource> probe_sums_, probe_readback_;  // (score_hud_probe)
    bool probe_pending_[kRing] = {};
    std::uint32_t probe_pending_cand_[kRing] = {}, probe_pending_tiles_[kRing] = {};
    std::uint32_t probe_prev_ = 0;  // the candidate of the probe the previous game frame brought (0: none)
    bool probe_flip_ = false;
    bool probe_pending_locked_[kRing] = {};
    bool probe_pending_ref_[kRing] = {};  // (the detection's confirmed map compared - see cs_probe_score's flag 1)
    bool probe_pending_cut_[kRing] = {};  // (a camera cut between the two frames)
    // The pick, the point in use checked, points set aside: fed one frame at a time (hud_learn_rules.hpp).
    fw::hudlearn::Rules hud_rules_;
    std::uint32_t probe_foot_cand_ = 0;  // (the point whose usual tiles kPProbeFoot holds)
    // The HUD map the detection itself learned, as build_no_warp_mask last left it - the probe's reference: 1 the combined
    // detection's (kPHudLearned), 2 the plain learned detection's (kPHudScore: a game without the upscaler's output - EDF6),
    // 0 none (the HUD map is the point's layer, a HUD-less picture's or the upscaler output's guess: never a reference).
    int hud_ref_ = 0;
    int probe_ref_kind_ = 0;  // (the reference the probes last compared with: a switch starts its size over - Rules::reference_reset)
    // A probed frame and the HUD detection of the same game frame, paired by the game frame (intake_seq_), not by the ring
    // slot: the two may be recorded in different command lists (split queues with the intake in pieces - "Fewer
    // interruptions" off), each in a slot of its own, and then a probe was read with the next frame's verdict.
    std::uint64_t intake_seq_ = 0;  // (game frames taken in - ingest)
    std::uint64_t probe_pending_seq_[kRing] = {}, hud_pending_seq_[kRing] = {};
    fw::hudlearn::Pairing probe_pairing_;
    void drain_probes();  // (each waiting probe with its frame's verdict, to the rules and probe.csv)
    std::FILE* probe_csv_ = nullptr;
    std::uint64_t probe_csv_row_ = 0;
    ComPtr<ID3D12Resource> warp_list_, warp_args_, warp_list_old_;  // (see ensure_warp_list; the old one kept until the next resize)
    ComPtr<ID3D12CommandSignature> dispatch_sig_;
    ComPtr<ID3D12Resource> ret_args_;
    ComPtr<ID3D12Resource> share_bins_;  // (follow_share: the depth bands, see cs_share_bins)
    static constexpr UINT kShareDiagBytes = 60 * 4;  // (share_bins_ from [240]: the bands' shares, then the diagnostics)
    ComPtr<ID3D12Resource> share_readback_;
    bool share_diag_ = false, share_diag_pending_[kRing] = {};
    std::uint64_t share_diag_frame_ = 0;
    ShareDiag share_diag_meta_[kRing];
    std::vector<ShareDiag> share_diags_;  // (sight reticles: the dispatches of the passes over the whole screen, cs_ret_args)
    bool ret_ran_ = false;             // (...the reticle passes ran last game frame)
    bool ret_restart_ = false;         // (...the layer to be made again from nothing: no sight's window seen for a while - see build_no_warp_mask)
    // The sight reticle layers (kPRetA/B, 64 MB each at 4K) only once a sight's window has been seen (cs_ret_args' dispatch
    // read back), created on a thread of their own - never on the intake or the refresh - and kept from then on. 128 MB
    // less in a session without sights.
    struct RetCreate { std::mutex mutex; ComPtr<ID3D12Resource> a, b; std::uint32_t w = 0, h = 0; std::atomic<bool> done{false}; bool failed = false; };
    std::shared_ptr<RetCreate> ret_create_;
    ComPtr<ID3D12Resource> ret_args_readback_;
    bool ret_args_pending_[kRing] = {};
    bool ret_window_seen_ = false;
    // (...made only once a window was seen in 12 of the last 16 game frames - a bit each, newest lowest; 4 cells or more:
    // a sight is aimed with steadily (the synthetic one: 1000 cells every frame); what a third-person character encloses
    // at the centre comes and goes - RE2 in 2 of 8 frames sampled, Armored Core VI's mech in 10 of 24. Kept wide on
    // purpose: a missed sight doubles its reticle, a layer made for nothing only costs memory (the guard frees it))
    std::uint64_t ret_seen_bits_ = 0;
    bool ret_layers_ready(std::uint32_t w, std::uint32_t h);
    // (...their game frames counted, and the one each layer texture - A, B - was last written in: see cs_ret_layer)
    std::uint32_t ret_frame_ = 0, ret_written_[2] = {};
    bool layer_pending_[kRing] = {};
    bool seam_pending_[kRing] = {};
    double seam_stored_ = 0, seam_linear_ = 0;  // (the blend space's misfit each way - see cs_layer_unblend)
    double layer_raw_ = 0, layer_enc_ = 0;      // (the layer's colour against the frame where opaque: as it is, encoded)
    // Whether a colour layer is laid as it holds it (its opaque pixels, counted as the misfits are): Armored Core VI's frame
    // matches its layer to 0.001 where opaque, Requiem's to 0.0012 - Cyberpunk 2077's lays its HUD twice as bright in linear
    // light (0.34 either way), the scenery taken out under its minimap and menus came out wrong and they tinted while
    // turning. Not fitting, or not measured yet: the layer's coverage alone, as before colour layers (ow_faint)
    double layer_opaque_ = 0;
    std::uint64_t layer_fit_frames_ = 0, layer_misfit_frames_ = 0;  // (frames whose opaque pixels fit, and not - see layer_fits_)
    bool layer_fits_ = false;
    bool blend_linear_ = false, layer_linear_ = false;
    int layer_trust_ = 0;
    bool layer_cover_only_[kRing] = {};  // (that readback: the coverage alone - see build_no_warp_mask)
    bool layer_motion_[kRing] = {};      // ...and checked by the scenery's motion (set_layer_check_motion)
    bool layer_check_motion_ = false, layer_prev_ok_ = false;
    bool ui_tag_hdr_skip_ = true;  // (see set_ui_tag_hdr_skip - on by default since 2026-11-29)  // (development: see set_layer_check_motion; kPLayerPrev: the frame before's layer)
    bool layer_full_ = false;            // ...the latest one read back: 90% of the screen or more
    bool layer_taken_ = false;           // ...one read back with some of it, under 90%: taken as the HUD, unchecked
    bool layer_learned_ = false;         // the last layer was the add-on's learned HUD point's (its absence: no word on the HUD)
    std::uint64_t layer_covered_ = 0, layer_drawn_over_ = 0, layer_frames_ = 0;
    double layer_frame_samples_ = 0;  // samples per frame (every second pixel each way)
    // Textures released once the GPU is past them (no waiting: no hitch), see retire.
    struct Retired { ComPtr<ID3D12Resource> texture; std::uint64_t after0, after1; };
    std::vector<Retired> retired_;
    void retire_texture(ComPtr<ID3D12Resource>& r);
    void retire(PrivateId id);
    void collect_retired();
    // Command allocators the GPU may still be running (a wait that ran out before them): kept until their queue is past `after`.
    struct RetiredAllocator { ComPtr<ID3D12CommandAllocator> allocator; int context; std::uint64_t after; };
    std::vector<RetiredAllocator> retired_allocators_;
    std::uint64_t allocators_replaced_ = 0;
    void reset_allocator(std::uint64_t needed);  // this frame's allocator reset, or replaced if its queue has not reached `needed`
    ComPtr<ID3D12QueryHeap> scene_stamps_;
    bool hud_pending_[kRing] = {}, hud_scene_pending_[kRing] = {}, hud_from_scene_ = false;
    double hud_scene_pixels_ = 1;
    HudStats hud_stats_;
    bool mask_ready_ = false, reset_hud_ = false;
    bool fill_ready_ = false;  // the scene behind the HUD was predicted for the current source (own warp)
    ComPtr<ID3D12Resource> partials_, sums_, fit_readback_;
    UINT partial_groups_ = 0;
    bool fit_pending_[kRing] = {};
    // (stencil_character: the histogram of stencil values - all pixels, attached ones - and its readback; the values' sums kept over frames,
    // the values taken as the character's, whether it was found lately)
    ComPtr<ID3D12Resource> sten_hist_, sten_readback_, sten_comp_;  // (sten_comp_: the player's pieces - see cs_sten_prune)
    UINT sten_comp_n_ = 0;
    bool sten_flip_ = false, sten_fringe_valid_ = false;  // (the fringe's brightness and verdict: this frame's and the one before - see cs_sten_elig)
    bool sten_pending_[kRing] = {};
    double sten_n_[256] = {}, sten_a_[256] = {}, sten_total_ = 0;
    std::uint32_t sten_set_[8] = {};
    bool sten_found_ = false, sten_ingested_ = false, sten_turning_ = false, sten_prev_ = false;
    void sten_learn(const std::uint32_t* counts);
    std::uint64_t fit_frame_[kRing] = {};
    bool fit_ready_ = false;
    bool keep_previous_ = false, previous_valid_ = false, previous_from_hudless_ = false, ingested_ = false, last_had_hudless_ = false;
    MotionFit fit_latest_;
    ComPtr<ID3D12PipelineState> cs_color_, cs_depth_, blit_;
    ComPtr<ID3DBlob> blit_vs_, blit_ps_;  // (the final pass, rebuilt for another output format)
    std::uint32_t color_space_ = 0;
    std::uint32_t fps_word_ = 0, fps_word_drawn_ = 0;  // (see set_fps_counter)
    std::uint32_t fps_extra_ = 0, fps_extra_drawn_ = 0;  // (its size and latency rows - set_fps_counter, set_latency_rows)
    std::uint32_t fps_extra2_ = 0, fps_extra2_drawn_ = 0;  // (its "WITH FG:" row - set_generated_row)
    OutputEffects* fx_ = nullptr;  // (see set_output_effects)
    void apply_color_space(std::uint32_t color_space);
    ComPtr<ID3D12DescriptorHeap> heap_, rtv_heap_;
    ComPtr<ID3D12DescriptorHeap> staging_;  // every descriptor as written; the shaders read copies (see table)
    std::uint64_t intakes_unallocated_ = 0;  // game frames left out: a texture they need could not be made (see ingest)
    UINT bank_used_[6]{}, bank_peak_ = 0;
    std::uint64_t bank_overflows_ = 0;
    UINT descriptor_size_ = 0, rtv_size_ = 0;
    ComPtr<ID3D12QueryHeap> timestamps_;
    ComPtr<ID3D12Resource> readback_;
    std::uint64_t timestamp_frequency_ = 1;
    std::uint64_t calib_gpu_ = 0, calib_cpu_ = 0;  // GetClockCalibration pair
    std::int64_t submit_qpc_[kRing] = {};
    FrameTiming timing_;
    std::uint64_t present_counter_ = 0;
    std::vector<std::string> notes_;
    UINT frame_latency_ = 1;
    PresentStats present_stats_;
    float gpu_ms_ = 0, intake_gpu_ms_ = 0;
    bool intake_slot_[kRing] = {}, continuation_slot_[kRing] = {}, skipped_slot_[kRing] = {};
    // Three stamps inside an intake (shared textures made readable, after depth/motion, after the colour
    // copies), one set per frame in flight.
    UINT samples_pending_bytes_ = 0;  // motion samples recorded, not read yet
    ComPtr<ID3D12QueryHeap> stage_stamps_;
    ComPtr<ID3D12Resource> stage_readback_;
    int stages_marked_ = 0;
    bool stage_valid_[kRing] = {};
    GpuUsage usage_;
    std::array<std::uint32_t, 2> submissions_{};
    static constexpr int kPassStamps = 32;
    ComPtr<ID3D12QueryHeap> pass_stamps_;
    ComPtr<ID3D12Resource> pass_readback_;
    std::uint8_t pass_ids_[kRing][kPassStamps] = {};
    int pass_count_[kRing] = {};
    PassTimes pass_times_;
    void mark_stage() {
        if (stage_stamps_ && stages_marked_ < 3) list_->EndQuery(stage_stamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frame_index_ * 3 + stages_marked_++);
    }

    Private private_[kPCount];
    Private front_[kPCount];  // the shown set (split queues; shown_id textures only)
    // (three_sets_, the intake in the game step 2a: the set shown before the shown one, kept whole - the two-frame blend's frame
    // before - so the intake never writes a set a warp may read; set_three_sets, off by default: a third set of VRAM)
    Private back_[kPCount];
    bool three_sets_ = false;
    DWORD pid_ = 0;
    std::uint64_t session_ = 0;
    ComPtr<ID3D12Fence> fence_game_;
    std::uint64_t pending_game_waits_[2] = {};  // game fence value the next submission of each context waits for
    struct SharedTex { ComPtr<ID3D12Resource> resource; std::uint32_t generation = 0; };
    SharedTex shared_[kSlots][kTexCount];
    std::vector<ID3D12Resource*> reading_;  // shared textures transitioned for this frame
    ID3D12Resource* srv_resource_[kSlots * kTexCount] = {};  // resource currently described at each source SRV index
};

// The QPC time the refresh entered the swap chain's Present, 0 outside it: the presenter's watchdog (main.cpp, WM_TIMER) -
// another process's hook there (the Steam overlay's, injected into the presenter) blocked for good, 2026-11-11 AC6 twice.
extern std::atomic<std::int64_t> g_present_entered;

}  // namespace fw
